#include "cache/backend.h"
#include "cache/hls_playlist.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>
#include <string>

namespace huxerui::media::detail {

namespace {

std::string Lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

std::optional<std::uint64_t> ParseTotalFromContentRange(std::string_view text) {
  const auto slash = text.rfind('/');
  if (slash == std::string_view::npos || slash + 1 >= text.size()) {
    return std::nullopt;
  }
  const auto total = text.substr(slash + 1);
  if (total == "*") {
    return std::nullopt;
  }
  try {
    return std::stoull(std::string(total));
  } catch (...) {
    return std::nullopt;
  }
}

} // namespace

bool PlatformHttpFetch(const HttpFetchRequest& request, const std::atomic<bool>& cancelled,
                       const std::function<bool(const HttpFetchResponse&)>& on_headers,
                       const std::function<bool(const std::uint8_t*, std::size_t)>& on_chunk,
                       std::string& error_message) {
  std::string current_url = request.url;
  for (int redirects = 0; redirects <= 5; ++redirects) {
    if (cancelled.load()) {
      return false;
    }
    const auto scheme_end = current_url.find("://");
    if (scheme_end == std::string::npos) {
      error_message = "Invalid media URL";
      return false;
    }
    const auto scheme = Lower(std::string_view(current_url).substr(0, scheme_end));
    if (scheme != "http") {
      error_message = "Linux MediaCache HTTP fetcher currently supports http:// URLs without a system TLS client";
      return false;
    }
    const auto host_start = scheme_end + 3;
    const auto path_start = current_url.find('/', host_start);
    const std::string authority = path_start == std::string::npos
                                      ? current_url.substr(host_start)
                                      : current_url.substr(host_start, path_start - host_start);
    const std::string path = path_start == std::string::npos ? "/" : current_url.substr(path_start);
    std::string host = authority;
    std::string port = "80";
    if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
      host = authority.substr(0, colon);
      port = authority.substr(colon + 1);
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &results) != 0 || !results) {
      error_message = "Could not resolve media host";
      return false;
    }
    int sock = -1;
    for (auto* entry = results; entry; entry = entry->ai_next) {
      sock = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
      if (sock < 0) {
        continue;
      }
      timeval tv{};
      tv.tv_sec = 15;
      ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      ::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      if (::connect(sock, entry->ai_addr, entry->ai_addrlen) == 0) {
        break;
      }
      ::close(sock);
      sock = -1;
    }
    ::freeaddrinfo(results);
    if (sock < 0) {
      error_message = "Could not connect to media host";
      return false;
    }

    std::ostringstream req;
    req << (request.head_only ? "HEAD " : "GET ") << path << " HTTP/1.1\r\n"
        << "Host: " << authority << "\r\n"
        << "Connection: close\r\n";
    for (const auto& [name, value] : request.headers) {
      req << name << ": " << value << "\r\n";
    }
    if (request.range_start) {
      req << "Range: bytes=" << *request.range_start << "-";
      if (request.range_end) {
        req << *request.range_end;
      }
      req << "\r\n";
    }
    req << "\r\n";
    const std::string raw_req = req.str();
    std::size_t sent = 0;
    while (sent < raw_req.size()) {
      const auto n = ::send(sock, raw_req.data() + sent, raw_req.size() - sent, MSG_NOSIGNAL);
      if (n <= 0) {
        ::close(sock);
        error_message = "Failed to send HTTP request";
        return false;
      }
      sent += static_cast<std::size_t>(n);
    }

    std::string buffer;
    std::array<std::uint8_t, 16384> chunk{};
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos && !cancelled.load()) {
      const auto n = ::recv(sock, chunk.data(), chunk.size(), 0);
      if (n <= 0) {
        break;
      }
      buffer.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(n));
      header_end = buffer.find("\r\n\r\n");
      if (buffer.size() > 65536) {
        break;
      }
    }
    if (header_end == std::string::npos) {
      ::close(sock);
      error_message = "Incomplete HTTP response headers";
      return false;
    }

    HttpFetchResponse parsed;
    parsed.final_url = current_url;
    std::string location;
    std::istringstream lines(buffer.substr(0, header_end));
    std::string status_line;
    if (std::getline(lines, status_line)) {
      std::istringstream parts(status_line);
      std::string version;
      parts >> version >> parsed.status_code;
    }
    std::string line;
    while (std::getline(lines, line)) {
      const auto colon = line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      const auto name = Lower(Trim(std::string_view(line).substr(0, colon)));
      const auto value = Trim(std::string_view(line).substr(colon + 1));
      if (name == "location") {
        location = value;
      } else if (name == "content-type") {
        parsed.content_type = value;
      } else if (name == "content-length") {
        try {
          parsed.content_length = std::stoull(value);
        } catch (...) {
        }
      } else if (name == "content-range") {
        parsed.total_length = ParseTotalFromContentRange(value);
      } else if (name == "accept-ranges") {
        parsed.accept_ranges = Lower(value).find("bytes") != std::string::npos;
      }
    }

    const bool is_redirect = parsed.status_code == 301 || parsed.status_code == 302 || parsed.status_code == 303 ||
                             parsed.status_code == 307 || parsed.status_code == 308;
    if (is_redirect && !location.empty() && redirects < 5) {
      ::close(sock);
      current_url = ResolveUri(current_url, location);
      continue;
    }

    if (on_headers && !on_headers(parsed)) {
      ::close(sock);
      return !cancelled.load();
    }
    if (request.head_only) {
      ::close(sock);
      return !cancelled.load();
    }

    const std::size_t body_offset = header_end + 4;
    if (body_offset < buffer.size() && on_chunk) {
      if (!on_chunk(reinterpret_cast<const std::uint8_t*>(buffer.data() + body_offset), buffer.size() - body_offset)) {
        ::close(sock);
        return !cancelled.load();
      }
    }
    while (!cancelled.load()) {
      const auto n = ::recv(sock, chunk.data(), chunk.size(), 0);
      if (n <= 0) {
        break;
      }
      if (on_chunk && !on_chunk(chunk.data(), static_cast<std::size_t>(n))) {
        break;
      }
    }
    ::close(sock);
    return !cancelled.load();
  }
  error_message = "Too many HTTP redirects";
  return false;
}

} // namespace huxerui::media::detail
