#include "hls_playlist.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace huxerui::media::detail {

namespace {

std::string Lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
  return value.size() >= suffix.size() && value.substr(value.size() - suffix.size()) == suffix;
}

bool ContainsQuotedUri(std::string_view line, std::size_t& value_start, std::size_t& value_end) {
  const auto uri_pos = line.find("URI=\"");
  if (uri_pos == std::string_view::npos) {
    return false;
  }
  value_start = uri_pos + 5;
  value_end = line.find('"', value_start);
  return value_end != std::string_view::npos;
}

} // namespace

bool IsHlsSource(std::string_view url, std::string_view mime_type) {
  const auto lower_mime = Lower(mime_type);
  if (lower_mime.find("mpegurl") != std::string::npos) {
    return true;
  }
  std::string_view path = url;
  if (const auto query = path.find_first_of("?#"); query != std::string_view::npos) {
    path = path.substr(0, query);
  }
  const auto lower_path = Lower(path);
  return EndsWith(lower_path, ".m3u8") || EndsWith(lower_path, ".m3u");
}

std::string ResolveUri(std::string_view base_url, std::string_view reference) {
  reference = Trim(reference);
  if (reference.empty()) {
    return std::string(base_url);
  }
  if (reference.starts_with("http://") || reference.starts_with("https://")) {
    return std::string(reference);
  }
  const auto scheme_end = base_url.find("://");
  if (scheme_end == std::string_view::npos) {
    return std::string(reference);
  }
  const auto scheme = base_url.substr(0, scheme_end);
  if (reference.starts_with("//")) {
    return std::string(scheme) + ":" + std::string(reference);
  }
  const auto authority_start = scheme_end + 3;
  const auto path_start = base_url.find('/', authority_start);
  const auto origin = path_start == std::string_view::npos ? base_url : base_url.substr(0, path_start);
  if (reference.starts_with("/")) {
    return std::string(origin) + std::string(reference);
  }
  std::string_view base_path = path_start == std::string_view::npos ? std::string_view("/") : base_url.substr(path_start);
  if (const auto query = base_path.find_first_of("?#"); query != std::string_view::npos) {
    base_path = base_path.substr(0, query);
  }
  const auto last_slash = base_path.rfind('/');
  const auto dir = last_slash == std::string_view::npos ? std::string_view("/") : base_path.substr(0, last_slash + 1);
  std::string joined = std::string(dir) + std::string(reference);

  // Normalize "." and ".." path segments before any query string.
  std::string suffix;
  if (const auto query = joined.find_first_of("?#"); query != std::string::npos) {
    suffix = joined.substr(query);
    joined.resize(query);
  }
  std::vector<std::string> segments;
  std::size_t pos = 0;
  while (pos < joined.size()) {
    const auto slash = joined.find('/', pos);
    const auto part = slash == std::string::npos ? joined.substr(pos) : joined.substr(pos, slash - pos);
    pos = slash == std::string::npos ? joined.size() : slash + 1;
    if (part.empty() || part == ".") {
      continue;
    }
    if (part == "..") {
      if (!segments.empty()) {
        segments.pop_back();
      }
      continue;
    }
    segments.push_back(part);
  }
  std::string normalized(origin);
  for (const auto& segment : segments) {
    normalized.push_back('/');
    normalized += segment;
  }
  if (segments.empty()) {
    normalized.push_back('/');
  }
  normalized += suffix;
  return normalized;
}

HlsParsedPlaylist ParseHlsPlaylist(std::string_view content, std::string_view base_url) {
  HlsParsedPlaylist parsed;
  bool next_is_variant = false;
  std::size_t pos = 0;
  while (pos < content.size()) {
    const auto nl = content.find('\n', pos);
    const auto raw = nl == std::string_view::npos ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    const auto line = Trim(raw);
    if (line.empty()) {
      continue;
    }
    if (line.starts_with("#EXT-X-STREAM-INF")) {
      parsed.is_master = true;
      next_is_variant = true;
      continue;
    }
    if (line.starts_with("#EXT-X-MAP")) {
      std::size_t start = 0, end = 0;
      if (ContainsQuotedUri(line, start, end)) {
        parsed.init_segment_urls.push_back(ResolveUri(base_url, line.substr(start, end - start)));
      }
      continue;
    }
    if (line.starts_with("#")) {
      continue;
    }
    const auto resolved = ResolveUri(base_url, line);
    if (next_is_variant) {
      parsed.variant_urls.push_back(resolved);
      next_is_variant = false;
    } else {
      parsed.media_segment_urls.push_back(resolved);
    }
  }
  return parsed;
}

std::string RewriteHlsPlaylist(std::string_view content, std::string_view base_url,
                               const std::function<std::string(std::string_view, bool)>& rewrite) {
  std::string out;
  out.reserve(content.size() + 256);
  bool next_is_variant = false;
  std::size_t pos = 0;
  while (pos < content.size()) {
    const auto nl = content.find('\n', pos);
    const auto raw = nl == std::string_view::npos ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    const auto line = Trim(raw);
    if (line.empty()) {
      out.push_back('\n');
      continue;
    }
    if (line.starts_with("#EXT-X-STREAM-INF")) {
      next_is_variant = true;
      out.append(line);
      out.push_back('\n');
      continue;
    }
    if (line.starts_with("#EXT-X-MEDIA") || line.starts_with("#EXT-X-MAP") || line.starts_with("#EXT-X-KEY") ||
        line.starts_with("#EXT-X-I-FRAME-STREAM-INF")) {
      std::size_t start = 0, end = 0;
      if (ContainsQuotedUri(line, start, end)) {
        const auto resolved = ResolveUri(base_url, line.substr(start, end - start));
        const bool is_sub_playlist = line.starts_with("#EXT-X-MEDIA") || line.starts_with("#EXT-X-I-FRAME-STREAM-INF");
        out.append(line.substr(0, start));
        out.append(rewrite(resolved, is_sub_playlist));
        out.append(line.substr(end));
        out.push_back('\n');
        continue;
      }
      out.append(line);
      out.push_back('\n');
      continue;
    }
    if (line.starts_with("#")) {
      out.append(line);
      out.push_back('\n');
      continue;
    }
    const auto resolved = ResolveUri(base_url, line);
    const bool is_sub_playlist = next_is_variant || IsHlsSource(resolved, {});
    next_is_variant = false;
    out.append(rewrite(resolved, is_sub_playlist));
    out.push_back('\n');
  }
  return out;
}

} // namespace huxerui::media::detail
