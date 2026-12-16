#pragma once

#include <huxerui/media_player.h>

#include <memory>
#include <utility>

namespace huxerui::media::detail {

struct InternalAccess {
  using PlayerImpl = MediaPlayer::Impl;
  using CacheImpl = MediaCache::Impl;
  using PrefetchImpl = MediaPrefetchTask::Impl;

  static const auto& Source(const MediaSource& source) noexcept {
    return source.value_;
  }

  static const std::shared_ptr<PlayerImpl>& Player(const MediaPlayer& player) noexcept {
    return player.impl_;
  }

  static MediaPlayer WrapPlayer(std::shared_ptr<PlayerImpl> impl) noexcept {
    return MediaPlayer(std::move(impl));
  }

  static const std::shared_ptr<CacheImpl>& Cache(const MediaCache& cache) noexcept {
    return cache.impl_;
  }

  static MediaCache WrapCache(std::shared_ptr<CacheImpl> impl) noexcept {
    return MediaCache(std::move(impl));
  }

  static MediaPrefetchTask WrapPrefetch(std::shared_ptr<PrefetchImpl> impl) noexcept {
    return MediaPrefetchTask(std::move(impl));
  }
};

using PlayerImpl = InternalAccess::PlayerImpl;
using CacheImpl = InternalAccess::CacheImpl;
using PrefetchImpl = InternalAccess::PrefetchImpl;

} // namespace huxerui::media::detail
