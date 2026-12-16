#include <huxerui/media_player.h>

#include "cache/backend.h"

#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#include "cache/cache_store.h"
#include "cache/hls_playlist.h"
#include "cache/local_proxy.h"
#endif

#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace huxerui::media {

void MediaPrefetchTask::Impl::Cancel() noexcept {
  const bool was_cancelled = cancelled.exchange(true);
  if (!was_cancelled && on_cancel) {
    try {
      on_cancel();
    } catch (...) {
    }
  }
  active.store(false);
}

namespace detail {

std::string EffectiveCacheKey(const MediaHttpSource& source) {
  return source.cache_key.empty() ? source.url : source.cache_key;
}

#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)

namespace {

std::filesystem::path ResolveCacheDirectory(const std::string& requested) {
  std::filesystem::path path =
      requested.empty() ? (std::filesystem::temp_directory_path() / "huxerui-media-cache") : std::filesystem::path(requested);
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  const auto canonical = std::filesystem::weakly_canonical(path, ec);
  return ec ? path : canonical;
}

class LocalCacheImpl final : public CacheImpl, public std::enable_shared_from_this<LocalCacheImpl> {
public:
  LocalCacheImpl(std::filesystem::path directory, std::uint64_t max_bytes)
      : config_{directory.string(), max_bytes}, store_(std::make_shared<CacheStore>(std::move(directory), max_bytes)) {}

  MediaCacheConfig Config() const override {
    return config_;
  }

  MediaPrefetchTask Prefetch(const MediaSource& source, const MediaPrefetchOptions& options,
                             std::function<void(const MediaPrefetchProgress&)> on_progress,
                             std::function<void(std::optional<MediaError>)> on_complete) override {
    auto task = std::make_shared<PrefetchImpl>();
    const auto& input = InternalAccess::Source(source);
    const auto* http = std::get_if<MediaHttpSource>(&input);
    if (!http) {
      task->active.store(false);
      if (on_complete) {
        on_complete(MediaError{MediaErrorCode::Unsupported, "HuxerUI media cache only prefetches HTTP(S) sources", {},
                               false});
      }
      return InternalAccess::WrapPrefetch(std::move(task));
    }
    MediaHttpSource copy = *http;
    auto self = shared_from_this();
    std::thread([self, task, copy = std::move(copy), options, on_progress = std::move(on_progress),
                 on_complete = std::move(on_complete)]() mutable {
      self->RunPrefetch(task, copy, options, on_progress, on_complete);
    }).detach();
    return InternalAccess::WrapPrefetch(std::move(task));
  }

  void Evict(std::string_view cache_key) override {
    store_->EvictGroup(cache_key);
  }

  void Clear() override {
    store_->Clear();
  }

  std::uint64_t UsageBytes() const override {
    return store_->UsageBytes();
  }

  std::string ResolvePlaybackUrl(const MediaHttpSource& source) override {
    std::lock_guard lock(proxy_mutex_);
    if (!proxy_) {
      proxy_ = std::make_unique<LocalMediaProxy>(store_);
    }
    return proxy_->RegisterSource(source);
  }

private:
  void RunPrefetch(const std::shared_ptr<PrefetchImpl>& task, const MediaHttpSource& source,
                   const MediaPrefetchOptions& options,
                   const std::function<void(const MediaPrefetchProgress&)>& on_progress,
                   const std::function<void(std::optional<MediaError>)>& on_complete) {
    const std::string group_key = EffectiveCacheKey(source);
    const auto finish = [&](std::optional<MediaError> error) {
      task->active.store(false);
      if (on_complete && !task->cancelled.load()) {
        on_complete(std::move(error));
      }
    };

    if (IsHlsSource(source.url, source.mime_type)) {
      PrefetchHls(task, source, group_key, options.max_bytes, on_progress, finish);
      return;
    }

    if (const auto existing = store_->Lookup(group_key); existing && existing->cached_bytes >= options.max_bytes) {
      if (on_progress) {
        on_progress({existing->cached_bytes, existing->total_length ? std::optional<std::uint64_t>(
                                                                          std::min(*existing->total_length, options.max_bytes))
                                                                    : std::optional<std::uint64_t>(options.max_bytes)});
      }
      finish(std::nullopt);
      return;
    }

    const auto existing = store_->Lookup(group_key);
    const std::uint64_t start_offset = existing ? existing->cached_bytes : 0;
    HttpFetchRequest req;
    req.url = source.url;
    req.headers = source.headers;
    req.range_start = start_offset;
    req.range_end = options.max_bytes - 1;
    std::uint64_t cursor = start_offset;
    std::optional<std::uint64_t> total_length = existing ? existing->total_length : std::nullopt;
    std::string content_type = existing ? existing->content_type : source.mime_type;
    int status_code = 0;
    std::string error_text;
    const bool ok = PlatformHttpFetch(
        req, task->cancelled,
        [&](const HttpFetchResponse& resp) {
          status_code = resp.status_code;
          if (status_code < 200 || status_code >= 300) {
            return false;
          }
          if (!resp.content_type.empty()) {
            content_type = resp.content_type;
          }
          if (resp.total_length) {
            total_length = resp.total_length;
          } else if (status_code == 200 && resp.content_length) {
            total_length = resp.content_length;
          }
          if (status_code == 200) {
            cursor = 0;
          }
          return true;
        },
        [&](const std::uint8_t* data, std::size_t size) {
          if (task->cancelled.load()) {
            return false;
          }
          const std::uint64_t remaining = cursor < options.max_bytes ? options.max_bytes - cursor : 0;
          const std::size_t to_store = static_cast<std::size_t>(std::min<std::uint64_t>(size, remaining));
          if (to_store > 0) {
            store_->WritePrefix(group_key, group_key, cursor, data, to_store, total_length, content_type);
            cursor += to_store;
            if (on_progress) {
              const std::uint64_t target = total_length ? std::min(*total_length, options.max_bytes) : options.max_bytes;
              on_progress({cursor, target});
            }
          }
          return cursor < options.max_bytes;
        },
        error_text);

    if (task->cancelled.load()) {
      task->active.store(false);
      return;
    }
    if (!ok || status_code < 200 || status_code >= 300) {
      finish(MediaError{MediaErrorCode::Network,
                        error_text.empty() ? "HuxerUI media prefetch failed" : error_text,
                        status_code ? std::to_string(status_code) : std::string{}, false});
      return;
    }
    finish(std::nullopt);
  }

  void PrefetchHls(const std::shared_ptr<PrefetchImpl>& task, const MediaHttpSource& source,
                   const std::string& group_key, std::uint64_t max_bytes,
                   const std::function<void(const MediaPrefetchProgress&)>& on_progress,
                   const std::function<void(std::optional<MediaError>)>& finish) {
    auto fetch_text = [&](const std::string& url, const std::string& entry_key, std::string& out_text,
                          std::string& out_final_url, std::string& out_error, int& out_status) -> bool {
      if (store_->ReadComplete(entry_key, out_text, nullptr, &out_final_url)) {
        if (out_final_url.empty()) {
          out_final_url = url;
        }
        return true;
      }
      HttpFetchRequest req;
      req.url = url;
      req.headers = source.headers;
      std::string content_type;
      const bool ok = PlatformHttpFetch(
          req, task->cancelled,
          [&](const HttpFetchResponse& resp) {
            out_status = resp.status_code;
            content_type = resp.content_type;
            if (!resp.final_url.empty()) {
              out_final_url = resp.final_url;
            }
            return out_status >= 200 && out_status < 300;
          },
          [&](const std::uint8_t* data, std::size_t size) {
            out_text.append(reinterpret_cast<const char*>(data), size);
            return !task->cancelled.load();
          },
          out_error);
      if (!ok || out_status < 200 || out_status >= 300) {
        return false;
      }
      if (out_final_url.empty()) {
        out_final_url = url;
      }
      store_->PutComplete(entry_key, group_key, reinterpret_cast<const std::uint8_t*>(out_text.data()),
                          out_text.size(), content_type.empty() ? "application/vnd.apple.mpegurl" : content_type,
                          out_final_url);
      return true;
    };

    std::string playlist_text;
    std::string active_url;
    std::string error_text;
    int status_code = 0;
    if (!fetch_text(source.url, group_key, playlist_text, active_url, error_text, status_code)) {
      finish(MediaError{MediaErrorCode::Network,
                        error_text.empty() ? "HuxerUI HLS playlist prefetch failed" : error_text,
                        status_code ? std::to_string(status_code) : std::string{}, false});
      return;
    }
    if (task->cancelled.load()) {
      task->active.store(false);
      return;
    }
    auto parsed = ParseHlsPlaylist(playlist_text, active_url);
    if (parsed.is_master && !parsed.variant_urls.empty()) {
      const std::string variant_url = parsed.variant_urls.front();
      std::string variant_text;
      std::string variant_final_url;
      if (!fetch_text(variant_url, group_key + "|pl|" + variant_url, variant_text, variant_final_url, error_text,
                      status_code)) {
        finish(MediaError{MediaErrorCode::Network,
                          error_text.empty() ? "HuxerUI HLS variant prefetch failed" : error_text,
                          status_code ? std::to_string(status_code) : std::string{}, false});
        return;
      }
      parsed = ParseHlsPlaylist(variant_text, variant_final_url);
    }

    std::vector<std::string> targets = parsed.init_segment_urls;
    targets.insert(targets.end(), parsed.media_segment_urls.begin(), parsed.media_segment_urls.end());
    std::uint64_t fetched_total = 0;
    for (const auto& segment_url : targets) {
      if (task->cancelled.load()) {
        task->active.store(false);
        return;
      }
      if (fetched_total >= max_bytes) {
        break;
      }
      const std::string seg_key = group_key + "|seg|" + segment_url;
      if (const auto existing = store_->Lookup(seg_key);
          existing && existing->total_length && existing->cached_bytes >= *existing->total_length) {
        fetched_total += existing->cached_bytes;
        if (on_progress) {
          on_progress({fetched_total, max_bytes});
        }
        continue;
      }
      HttpFetchRequest seg_req;
      seg_req.url = segment_url;
      seg_req.headers = source.headers;
      std::string seg_data;
      std::string seg_type;
      int seg_status = 0;
      const bool seg_ok = PlatformHttpFetch(
          seg_req, task->cancelled,
          [&](const HttpFetchResponse& resp) {
            seg_status = resp.status_code;
            seg_type = resp.content_type;
            return seg_status >= 200 && seg_status < 300;
          },
          [&](const std::uint8_t* data, std::size_t size) {
            seg_data.append(reinterpret_cast<const char*>(data), size);
            return !task->cancelled.load();
          },
          error_text);
      if (task->cancelled.load()) {
        task->active.store(false);
        return;
      }
      if (!seg_ok || seg_status < 200 || seg_status >= 300) {
        finish(MediaError{MediaErrorCode::Network,
                          error_text.empty() ? "HuxerUI HLS segment prefetch failed" : error_text,
                          seg_status ? std::to_string(seg_status) : std::string{}, false});
        return;
      }
      store_->PutComplete(seg_key, group_key, reinterpret_cast<const std::uint8_t*>(seg_data.data()), seg_data.size(),
                          seg_type);
      fetched_total += seg_data.size();
      if (on_progress) {
        on_progress({fetched_total, max_bytes});
      }
    }
    finish(std::nullopt);
  }

  MediaCacheConfig config_;
  std::shared_ptr<CacheStore> store_;
  std::mutex proxy_mutex_;
  std::unique_ptr<LocalMediaProxy> proxy_;
};

} // namespace

std::shared_ptr<CacheImpl> OpenPlatformMediaCache(MediaCacheConfig config) {
  static std::mutex registry_mutex;
  static std::unordered_map<std::string, std::weak_ptr<LocalCacheImpl>> registry;
  const auto directory = ResolveCacheDirectory(config.directory);
  const std::string key = directory.string();
  std::lock_guard lock(registry_mutex);
  if (auto found = registry.find(key); found != registry.end()) {
    if (auto existing = found->second.lock()) {
      return existing;
    }
  }
  auto created = std::make_shared<LocalCacheImpl>(directory, config.max_bytes);
  registry[key] = created;
  return created;
}

void InstallMediaCache(ApplicationContext&) {}

#endif

} // namespace detail

void MediaPrefetchTask::Cancel() const noexcept {
  if (impl_) {
    impl_->Cancel();
  }
}

bool MediaPrefetchTask::IsActive() const noexcept {
  return impl_ && impl_->active.load();
}

MediaCache MediaCache::Open(MediaCacheConfig config) {
  if (config.max_bytes == 0) {
    throw std::invalid_argument("HuxerUI media cache max_bytes must be positive");
  }
  return MediaCache(detail::OpenPlatformMediaCache(std::move(config)));
}

bool MediaCache::IsValid() const noexcept {
  return static_cast<bool>(impl_);
}

MediaCacheConfig MediaCache::Config() const {
  return impl_ ? impl_->Config() : MediaCacheConfig{};
}

MediaPrefetchTask MediaCache::Prefetch(const MediaSource& source, MediaPrefetchOptions options,
                                       std::function<void(const MediaPrefetchProgress&)> on_progress,
                                       std::function<void(std::optional<MediaError>)> on_complete) const {
  if (options.max_bytes == 0) {
    throw std::invalid_argument("HuxerUI media prefetch max_bytes must be positive");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media cache handle is invalid");
  }
  return impl_->Prefetch(source, options, std::move(on_progress), std::move(on_complete));
}

void MediaCache::Evict(std::string_view cache_key) const {
  if (impl_) {
    impl_->Evict(cache_key);
  }
}

void MediaCache::Clear() const {
  if (impl_) {
    impl_->Clear();
  }
}

std::uint64_t MediaCache::UsageBytes() const {
  return impl_ ? impl_->UsageBytes() : 0;
}

} // namespace huxerui::media
