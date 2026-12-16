#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <huxerui/app.h>
#include <huxerui/media_player.h>

#include "player/internal_access.h"

namespace huxerui::media {

class MediaPrefetchTask::Impl {
public:
  std::atomic<bool> cancelled{false};
  std::atomic<bool> active{true};
  std::function<void()> on_cancel;

  void Cancel() noexcept;
};

class MediaCache::Impl {
public:
  virtual ~Impl() = default;

  virtual MediaCacheConfig Config() const = 0;

  virtual MediaPrefetchTask Prefetch(const MediaSource& source, const MediaPrefetchOptions& options,
                                     std::function<void(const MediaPrefetchProgress&)> on_progress,
                                     std::function<void(std::optional<MediaError>)> on_complete) = 0;

  virtual void Evict(std::string_view cache_key) = 0;

  virtual void Clear() = 0;

  virtual std::uint64_t UsageBytes() const = 0;

  virtual std::string ResolvePlaybackUrl(const MediaHttpSource& source) {
    return source.url;
  }
};

namespace detail {

struct HttpFetchRequest {
  std::string url;
  std::map<std::string, std::string, std::less<>> headers;
  std::optional<std::uint64_t> range_start;
  std::optional<std::uint64_t> range_end;
  bool head_only = false;
};

struct HttpFetchResponse {
  int status_code = 0;
  std::string final_url;
  std::string content_type;
  std::optional<std::uint64_t> content_length;
  std::optional<std::uint64_t> total_length;
  bool accept_ranges = false;
};

/// Platform HTTP(S) client used by LocalMediaProxy and MediaCache::Prefetch on Apple, Windows, and Linux.
bool PlatformHttpFetch(const HttpFetchRequest& request, const std::atomic<bool>& cancelled,
                       const std::function<bool(const HttpFetchResponse&)>& on_headers,
                       const std::function<bool(const std::uint8_t*, std::size_t)>& on_chunk,
                       std::string& error_message);

/// Registers platform-specific cache runtime hooks (such as Android MediaCacheModule).
void InstallMediaCache(ApplicationContext& context);

/// Opens the platform-specific MediaCache implementation for MediaCache::Open().
std::shared_ptr<CacheImpl> OpenPlatformMediaCache(MediaCacheConfig config);

/// Returns the effective cache key (explicit cache_key if nonempty, otherwise url).
std::string EffectiveCacheKey(const MediaHttpSource& source);

} // namespace detail

} // namespace huxerui::media
