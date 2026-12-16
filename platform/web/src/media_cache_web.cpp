#include "cache/backend.h"

namespace huxerui::media::detail {

namespace {

class WebCacheImpl final : public CacheImpl {
public:
  explicit WebCacheImpl(MediaCacheConfig config) : config_(std::move(config)) {}

  MediaCacheConfig Config() const override {
    return config_;
  }

  MediaPrefetchTask Prefetch(const MediaSource&, const MediaPrefetchOptions&,
                             std::function<void(const MediaPrefetchProgress&)>,
                             std::function<void(std::optional<MediaError>)> on_complete) override {
    auto task = std::make_shared<PrefetchImpl>();
    task->active.store(false);
    if (on_complete) {
      on_complete(MediaError{MediaErrorCode::Unsupported, "Disk media caching is unavailable in browser environments",
                             {}, false});
    }
    return InternalAccess::WrapPrefetch(std::move(task));
  }

  void Evict(std::string_view) override {}

  void Clear() override {}

  std::uint64_t UsageBytes() const override {
    return 0;
  }

private:
  MediaCacheConfig config_;
};

} // namespace

std::shared_ptr<CacheImpl> OpenPlatformMediaCache(MediaCacheConfig config) {
  return std::make_shared<WebCacheImpl>(std::move(config));
}

void InstallMediaCache(ApplicationContext&) {}

} // namespace huxerui::media::detail
