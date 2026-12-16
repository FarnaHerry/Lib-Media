#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)

#include "local_proxy.h"
#include "hls_playlist.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace huxerui::media::detail {

namespace {

constexpr std::size_t kProxyWorkerCount = 8;
constexpr std::size_t kMaxPendingClients = 64;

void ConfigureClientSocketTimeouts(std::intptr_t handle) {
#if defined(_WIN32)
  DWORD recv_ms = 10000;
  DWORD send_ms = 15000;
  ::setsockopt(static_cast<SOCKET>(handle), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recv_ms),
               sizeof(recv_ms));
  ::setsockopt(static_cast<SOCKET>(handle), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_ms),
               sizeof(send_ms));
#else
  timeval recv_tv{};
  recv_tv.tv_sec = 10;
  timeval send_tv{};
  send_tv.tv_sec = 15;
  ::setsockopt(static_cast<int>(handle), SOL_SOCKET, SO_RCVTIMEO, &recv_tv, sizeof(recv_tv));
  ::setsockopt(static_cast<int>(handle), SOL_SOCKET, SO_SNDTIMEO, &send_tv, sizeof(send_tv));
#endif
}

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

void CloseSocket(std::intptr_t handle) noexcept {
  if (static_cast<NativeSocket>(handle) != INVALID_SOCKET) {
    closesocket(static_cast<NativeSocket>(handle));
  }
}

void EnsureSocketsInitialized() {
  static std::once_flag flag;
  std::call_once(flag, [] {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  });
}
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

void CloseSocket(std::intptr_t handle) noexcept {
  if (handle >= 0) {
    ::close(static_cast<int>(handle));
  }
}

void EnsureSocketsInitialized() {}
#endif

bool SendAll(std::intptr_t handle, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const char*>(data);
  std::size_t sent_total = 0;
  while (sent_total < size) {
    int flags = 0;
#if defined(__linux__)
    flags = MSG_NOSIGNAL;
#endif
    const auto written =
        ::send(static_cast<NativeSocket>(handle), bytes + sent_total, static_cast<int>(size - sent_total), flags);
    if (written <= 0) {
      return false;
    }
    sent_total += static_cast<std::size_t>(written);
  }
  return true;
}

bool SendString(std::intptr_t handle, std::string_view text) {
  return SendAll(handle, text.data(), text.size());
}

void SendErrorResponse(std::intptr_t handle, int status_code, std::string_view reason) {
  std::ostringstream out;
  out << "HTTP/1.1 " << status_code << ' ' << reason
      << "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  SendString(handle, out.str());
}

std::string InferExtension(std::string_view url, std::string_view mime_type, bool is_hls) {
  if (is_hls) {
    return ".m3u8";
  }
  std::string_view path = url;
  if (const auto q = path.find_first_of("?#"); q != std::string_view::npos) {
    path = path.substr(0, q);
  }
  const auto slash = path.rfind('/');
  const auto leaf = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const auto dot = leaf.rfind('.');
  if (dot != std::string_view::npos && dot + 1 < leaf.size() && leaf.size() - dot <= 8) {
    std::string ext(leaf.substr(dot));
    const bool safe = std::all_of(ext.begin() + 1, ext.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
    if (safe) {
      return ext;
    }
  }
  if (mime_type.find("mp4") != std::string_view::npos) {
    return ".mp4";
  }
  if (mime_type.find("mp2t") != std::string_view::npos) {
    return ".ts";
  }
  if (mime_type.find("webm") != std::string_view::npos) {
    return ".webm";
  }
  return ".bin";
}

std::string DefaultContentType(std::string_view mime_type, std::string_view url, bool is_hls) {
  if (!mime_type.empty()) {
    return std::string(mime_type);
  }
  if (is_hls) {
    return "application/vnd.apple.mpegurl";
  }
  const auto ext = InferExtension(url, {}, false);
  if (ext == ".mp4" || ext == ".m4s" || ext == ".m4v") {
    return "video/mp4";
  }
  if (ext == ".m4a") {
    return "audio/mp4";
  }
  if (ext == ".ts") {
    return "video/mp2t";
  }
  if (ext == ".mov") {
    return "video/quicktime";
  }
  if (ext == ".webm") {
    return "video/webm";
  }
  if (ext == ".mp3") {
    return "audio/mpeg";
  }
  return "application/octet-stream";
}

bool ParseByteRange(std::string_view header_value, std::optional<std::uint64_t>& start,
                    std::optional<std::uint64_t>& end) {
  const auto eq = header_value.find("bytes=");
  if (eq == std::string_view::npos) {
    return false;
  }
  auto spec = header_value.substr(eq + 6);
  if (const auto comma = spec.find(','); comma != std::string_view::npos) {
    spec = spec.substr(0, comma);
  }
  const auto dash = spec.find('-');
  if (dash == std::string_view::npos) {
    return false;
  }
  const auto left = spec.substr(0, dash);
  const auto right = spec.substr(dash + 1);
  if (left.empty()) {
    return false;
  }
  try {
    start = std::stoull(std::string(left));
    if (!right.empty()) {
      end = std::stoull(std::string(right));
      if (*end < *start) {
        return false;
      }
    }
    return true;
  } catch (...) {
    return false;
  }
}

} // namespace

LocalMediaProxy::LocalMediaProxy(std::shared_ptr<CacheStore> store) : store_(std::move(store)) {
  EnsureSocketsInitialized();
  const NativeSocket sock = ::socket(AF_INET, SOCK_STREAM, 0);
  if (sock == kInvalidSocket) {
    throw std::runtime_error("HuxerUI media cache proxy could not create loopback socket");
  }
  int reuse = 1;
  ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(sock, 32) != 0) {
    CloseSocket(static_cast<std::intptr_t>(sock));
    throw std::runtime_error("HuxerUI media cache proxy could not bind loopback socket");
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    CloseSocket(static_cast<std::intptr_t>(sock));
    throw std::runtime_error("HuxerUI media cache proxy could not query loopback port");
  }
  listen_socket_ = static_cast<std::intptr_t>(sock);
  port_ = ntohs(addr.sin_port);
  workers_.reserve(kProxyWorkerCount);
  for (std::size_t i = 0; i < kProxyWorkerCount; ++i) {
    workers_.emplace_back([this] { WorkerLoop(); });
  }
  accept_thread_ = std::thread([this] { AcceptLoop(); });
}

LocalMediaProxy::~LocalMediaProxy() {
  stopping_.store(true);
  // Wake the blocking accept() loop reliably across macOS, iOS, Linux, and Windows.
  if (port_ != 0) {
    const NativeSocket wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake != kInvalidSocket) {
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = htons(port_);
      ::connect(wake, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
      CloseSocket(static_cast<std::intptr_t>(wake));
    }
  }
  CloseSocket(listen_socket_);
  listen_socket_ = -1;
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  {
    std::lock_guard lock(queue_mutex_);
    while (!pending_clients_.empty()) {
      CloseSocket(pending_clients_.front());
      pending_clients_.pop_front();
    }
  }
  queue_cv_.notify_all();
  for (auto& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
}

std::string LocalMediaProxy::RegisterRouteLocked(Route route) {
  std::string dedupe = route.url + "|" + route.cache_key + "|" + route.mime_type + "|" + (route.is_hls ? "1" : "0");
  for (const auto& [k, v] : route.headers) {
    dedupe += "|" + k + "=" + v;
  }
  const auto existing = dedupe_tokens_.find(dedupe);
  std::string token;
  if (existing != dedupe_tokens_.end()) {
    token = existing->second;
  } else {
    token = std::to_string(next_token_++);
    const std::string ext = InferExtension(route.url, route.mime_type, route.is_hls);
    const std::string full_token = token + ext;
    dedupe_tokens_.emplace(std::move(dedupe), full_token);
    routes_.emplace(full_token, std::move(route));
    token = full_token;
  }
  return "http://127.0.0.1:" + std::to_string(port_) + "/m/" + token;
}

std::string LocalMediaProxy::RegisterSource(const MediaHttpSource& source) {
  Route route;
  route.url = source.url;
  route.headers = source.headers;
  route.group_key = EffectiveCacheKey(source);
  route.cache_key = route.group_key;
  route.mime_type = source.mime_type;
  route.is_hls = IsHlsSource(source.url, source.mime_type);
  std::lock_guard lock(mutex_);
  return RegisterRouteLocked(std::move(route));
}

void LocalMediaProxy::AcceptLoop() {
  while (!stopping_.load()) {
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const NativeSocket client =
        ::accept(static_cast<NativeSocket>(listen_socket_), reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (client == kInvalidSocket) {
      if (stopping_.load()) {
        break;
      }
      continue;
    }
    if (stopping_.load()) {
      CloseSocket(static_cast<std::intptr_t>(client));
      break;
    }
#if defined(__APPLE__)
    int no_sigpipe = 1;
    ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
    ConfigureClientSocketTimeouts(static_cast<std::intptr_t>(client));
    {
      std::lock_guard lock(queue_mutex_);
      if (pending_clients_.size() >= kMaxPendingClients) {
        SendErrorResponse(static_cast<std::intptr_t>(client), 503, "Service Unavailable");
        CloseSocket(static_cast<std::intptr_t>(client));
        continue;
      }
      pending_clients_.push_back(static_cast<std::intptr_t>(client));
    }
    queue_cv_.notify_one();
  }
}

void LocalMediaProxy::WorkerLoop() {
  for (;;) {
    std::intptr_t client_handle = -1;
    {
      std::unique_lock lock(queue_mutex_);
      queue_cv_.wait(lock, [this] { return stopping_.load() || !pending_clients_.empty(); });
      if (stopping_.load() && pending_clients_.empty()) {
        return;
      }
      client_handle = pending_clients_.front();
      pending_clients_.pop_front();
    }
    HandleClient(client_handle);
    CloseSocket(client_handle);
  }
}

void LocalMediaProxy::HandleClient(std::intptr_t client_socket) {
  std::string raw_request;
  std::array<char, 4096> chunk{};
  while (raw_request.find("\r\n\r\n") == std::string::npos && raw_request.size() < 32768) {
    const auto count =
        ::recv(static_cast<NativeSocket>(client_socket), chunk.data(), static_cast<int>(chunk.size()), 0);
    if (count <= 0) {
      return;
    }
    raw_request.append(chunk.data(), static_cast<std::size_t>(count));
  }
  const auto first_line_end = raw_request.find("\r\n");
  if (first_line_end == std::string::npos) {
    SendErrorResponse(client_socket, 400, "Bad Request");
    return;
  }
  std::istringstream req_line(raw_request.substr(0, first_line_end));
  std::string method, target, version;
  req_line >> method >> target >> version;
  const bool head_only = method == "HEAD";
  if (method != "GET" && !head_only) {
    SendErrorResponse(client_socket, 405, "Method Not Allowed");
    return;
  }
  if (!target.starts_with("/m/")) {
    SendErrorResponse(client_socket, 404, "Not Found");
    return;
  }
  std::string token = target.substr(3);
  if (const auto q = token.find('?'); q != std::string::npos) {
    token.resize(q);
  }
  std::optional<std::uint64_t> range_start;
  std::optional<std::uint64_t> range_end;
  std::size_t pos = first_line_end + 2;
  while (pos < raw_request.size()) {
    const auto line_end = raw_request.find("\r\n", pos);
    if (line_end == std::string::npos || line_end == pos) {
      break;
    }
    const std::string_view line(raw_request.data() + pos, line_end - pos);
    pos = line_end + 2;
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    std::string header_name(line.substr(0, colon));
    std::transform(header_name.begin(), header_name.end(), header_name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (header_name == "range") {
      ParseByteRange(line.substr(colon + 1), range_start, range_end);
    }
  }
  Route route;
  {
    std::lock_guard lock(mutex_);
    const auto found = routes_.find(token);
    if (found == routes_.end()) {
      SendErrorResponse(client_socket, 404, "Not Found");
      return;
    }
    route = found->second;
  }
  if (route.is_hls) {
    ServeHlsPlaylist(client_socket, route, head_only);
  } else {
    ServeProgressive(client_socket, route, head_only, range_start, range_end);
  }
}

void LocalMediaProxy::ServeHlsPlaylist(std::intptr_t socket, const Route& route, bool head_only) {
  std::string playlist;
  std::string content_type;
  std::string base_url;
  if (!store_->ReadComplete(route.cache_key, playlist, &content_type, &base_url)) {
    HttpFetchRequest req;
    req.url = route.url;
    req.headers = route.headers;
    std::string body;
    std::string error;
    int status = 0;
    const bool ok = PlatformHttpFetch(
        req, stopping_,
        [&](const HttpFetchResponse& resp) {
          status = resp.status_code;
          content_type = resp.content_type;
          if (!resp.final_url.empty()) {
            base_url = resp.final_url;
          }
          return status >= 200 && status < 300;
        },
        [&](const std::uint8_t* data, std::size_t size) {
          body.append(reinterpret_cast<const char*>(data), size);
          return true;
        },
        error);
    if (!ok || status < 200 || status >= 300) {
      SendErrorResponse(socket, status >= 400 ? status : 502, "Bad Gateway");
      return;
    }
    playlist = std::move(body);
    if (base_url.empty()) {
      base_url = route.url;
    }
    store_->PutComplete(route.cache_key, route.group_key, reinterpret_cast<const std::uint8_t*>(playlist.data()),
                        playlist.size(), content_type.empty() ? "application/vnd.apple.mpegurl" : content_type,
                        base_url);
  }
  if (base_url.empty()) {
    base_url = route.url;
  }
  const std::string rewritten = RewriteHlsPlaylist(
      playlist, base_url, [this, &route](std::string_view resolved_url, bool is_playlist) {
        Route child;
        child.url = std::string(resolved_url);
        child.headers = route.headers;
        child.group_key = route.group_key;
        child.cache_key = route.group_key + (is_playlist ? "|pl|" : "|seg|") + child.url;
        child.is_hls = is_playlist;
        std::lock_guard lock(mutex_);
        return RegisterRouteLocked(std::move(child));
      });
  std::ostringstream headers;
  headers << "HTTP/1.1 200 OK\r\n"
          << "Content-Type: " << DefaultContentType(content_type, route.url, true) << "\r\n"
          << "Content-Length: " << rewritten.size() << "\r\n"
          << "Connection: close\r\n\r\n";
  if (!SendString(socket, headers.str()) || head_only) {
    return;
  }
  SendString(socket, rewritten);
}

void LocalMediaProxy::ServeProgressive(std::intptr_t socket, const Route& route, bool head_only,
                                       std::optional<std::uint64_t> range_start,
                                       std::optional<std::uint64_t> range_end) {
  const auto cached = store_->Lookup(route.cache_key);
  const bool has_range = range_start.has_value();
  const std::uint64_t start = range_start.value_or(0);

  // Fast path: full requested range is already satisfied from disk cache without touching the network.
  if (cached && cached->total_length && *cached->total_length > 0) {
    const std::uint64_t total = *cached->total_length;
    if (start >= total) {
      SendErrorResponse(socket, 416, "Range Not Satisfiable");
      return;
    }
    const std::uint64_t wanted_end = range_end ? std::min(*range_end, total - 1) : (total - 1);
    if (wanted_end < cached->cached_bytes) {
      const std::uint64_t length = wanted_end - start + 1;
      std::ostringstream out;
      if (has_range) {
        out << "HTTP/1.1 206 Partial Content\r\n"
            << "Content-Range: bytes " << start << '-' << wanted_end << '/' << total << "\r\n";
      } else {
        out << "HTTP/1.1 200 OK\r\n";
      }
      out << "Accept-Ranges: bytes\r\n"
          << "Content-Type: " << DefaultContentType(cached->content_type, route.url, false) << "\r\n"
          << "Content-Length: " << length << "\r\n"
          << "Connection: close\r\n\r\n";
      if (!SendString(socket, out.str()) || head_only) {
        return;
      }
      std::array<std::uint8_t, 32768> buf{};
      std::uint64_t cursor = start;
      while (cursor <= wanted_end && !stopping_.load()) {
        const std::size_t to_read = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), wanted_end - cursor + 1));
        const std::size_t got = store_->ReadRange(route.cache_key, cursor, buf.data(), to_read);
        if (got == 0 || !SendAll(socket, buf.data(), got)) {
          return;
        }
        cursor += got;
      }
      return;
    }
  }

  // Partial prefix hit: serve cached prefix immediately, then stream remainder from origin and extend disk cache.
  if (cached && !head_only && start < cached->cached_bytes && cached->total_length && *cached->total_length > 0) {
    const std::uint64_t total = *cached->total_length;
    const std::uint64_t wanted_end = range_end ? std::min(*range_end, total - 1) : (total - 1);
    const std::uint64_t length = wanted_end - start + 1;
    std::ostringstream out;
    if (has_range) {
      out << "HTTP/1.1 206 Partial Content\r\n"
          << "Content-Range: bytes " << start << '-' << wanted_end << '/' << total << "\r\n";
    } else {
      out << "HTTP/1.1 200 OK\r\n";
    }
    out << "Accept-Ranges: bytes\r\n"
        << "Content-Type: " << DefaultContentType(cached->content_type, route.url, false) << "\r\n"
        << "Content-Length: " << length << "\r\n"
        << "Connection: close\r\n\r\n";
    if (!SendString(socket, out.str())) {
      return;
    }
    std::array<std::uint8_t, 32768> buf{};
    std::uint64_t cursor = start;
    const std::uint64_t cached_end = std::min(wanted_end, cached->cached_bytes - 1);
    while (cursor <= cached_end && !stopping_.load()) {
      const std::size_t to_read =
          static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), cached_end - cursor + 1));
      const std::size_t got = store_->ReadRange(route.cache_key, cursor, buf.data(), to_read);
      if (got == 0 || !SendAll(socket, buf.data(), got)) {
        return;
      }
      cursor += got;
    }
    if (cursor > wanted_end) {
      return;
    }
    HttpFetchRequest tail_req;
    tail_req.url = route.url;
    tail_req.headers = route.headers;
    tail_req.range_start = cursor;
    tail_req.range_end = wanted_end;
    std::string error;
    std::string ctype = cached->content_type;
    std::uint64_t write_cursor = cursor;
    PlatformHttpFetch(
        tail_req, stopping_,
        [&](const HttpFetchResponse& resp) {
          if (!resp.content_type.empty()) {
            ctype = resp.content_type;
          }
          return resp.status_code == 206 || (resp.status_code == 200 && cursor == 0);
        },
        [&](const std::uint8_t* data, std::size_t size) {
          const std::size_t clamped =
              static_cast<std::size_t>(std::min<std::uint64_t>(size, wanted_end - write_cursor + 1));
          if (clamped == 0) {
            return false;
          }
          store_->WritePrefix(route.cache_key, route.group_key, write_cursor, data, clamped, total, ctype);
          write_cursor += clamped;
          return SendAll(socket, data, clamped) && write_cursor <= wanted_end;
        },
        error);
    return;
  }

  // Direct origin fetch (cache miss or mid-file seek); streams to client and populates cache when contiguous from 0.
  HttpFetchRequest req;
  req.url = route.url;
  req.headers = route.headers;
  req.range_start = range_start;
  req.range_end = range_end;
  req.head_only = head_only;
  bool headers_sent = false;
  std::uint64_t write_cursor = start;
  std::optional<std::uint64_t> total_length;
  std::string content_type;
  int upstream_status = 0;
  std::string error;
  PlatformHttpFetch(
      req, stopping_,
      [&](const HttpFetchResponse& resp) {
        upstream_status = resp.status_code;
        if (resp.status_code < 200 || resp.status_code >= 300) {
          return false;
        }
        content_type = resp.content_type;
        total_length = resp.total_length;
        if (!total_length && resp.status_code == 200 && resp.content_length) {
          total_length = resp.content_length;
        }
        if (resp.status_code == 200) {
          write_cursor = 0;
        }
        std::ostringstream out;
        if (resp.status_code == 206 && total_length && *total_length > 0) {
          const std::uint64_t end =
              range_end ? std::min(*range_end, *total_length - 1)
                        : (resp.content_length ? start + *resp.content_length - 1 : *total_length - 1);
          out << "HTTP/1.1 206 Partial Content\r\n"
              << "Content-Range: bytes " << start << '-' << end << '/' << *total_length << "\r\n"
              << "Content-Length: " << (end - start + 1) << "\r\n";
        } else {
          out << "HTTP/1.1 200 OK\r\n";
          if (resp.content_length) {
            out << "Content-Length: " << *resp.content_length << "\r\n";
          }
        }
        out << "Accept-Ranges: bytes\r\n"
            << "Content-Type: " << DefaultContentType(content_type, route.url, false) << "\r\n"
            << "Connection: close\r\n\r\n";
        headers_sent = SendString(socket, out.str());
        return headers_sent && !head_only;
      },
      [&](const std::uint8_t* data, std::size_t size) {
        if (!headers_sent) {
          return false;
        }
        store_->WritePrefix(route.cache_key, route.group_key, write_cursor, data, size, total_length, content_type);
        write_cursor += size;
        return SendAll(socket, data, size);
      },
      error);
  if (!headers_sent) {
    SendErrorResponse(socket, upstream_status >= 400 ? upstream_status : 502, "Bad Gateway");
  }
}

} // namespace huxerui::media::detail

#endif
