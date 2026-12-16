#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace huxerui::media::detail {

struct HlsParsedPlaylist {
  bool is_master = false;
  std::vector<std::string> variant_urls;
  std::vector<std::string> init_segment_urls;
  std::vector<std::string> media_segment_urls;
};

/// Returns true when the URL path or MIME type indicates an HLS (.m3u8) playlist.
bool IsHlsSource(std::string_view url, std::string_view mime_type);

/// Resolves a relative or absolute URI reference against a base HTTP(S) URL.
std::string ResolveUri(std::string_view base_url, std::string_view reference);

/// Parses an HLS master or media playlist and resolves referenced URIs against base_url.
HlsParsedPlaylist ParseHlsPlaylist(std::string_view content, std::string_view base_url);

/// Rewrites segment, map, key, and variant URIs in an HLS playlist using the supplied rewriter callback.
std::string RewriteHlsPlaylist(std::string_view content, std::string_view base_url,
                               const std::function<std::string(std::string_view resolved_url, bool is_playlist)>& rewrite);

} // namespace huxerui::media::detail
