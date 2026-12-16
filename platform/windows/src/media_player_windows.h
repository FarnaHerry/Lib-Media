#pragma once

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>

#include <mfmediaengine.h>

#include "player/state.h"
#include "player/video_geometry.h"

namespace huxerui::media::detail {

struct WindowsVideoRectangles {
  MFVideoNormalizedRect source;
  RECT destination;
};

inline std::optional<WindowsVideoRectangles> FitWindowsVideo(Size source, Size bounds,
                                                             const VideoSurfaceProperties& properties) {
  const auto fitted = FitVideo(source, bounds, properties);
  if (fitted.width <= 0 || fitted.height <= 0) {
    return {};
  }
  const float left = std::max(0.0F, fitted.x);
  const float top = std::max(0.0F, fitted.y);
  const float right = std::min(bounds.width, fitted.x + fitted.width);
  const float bottom = std::min(bounds.height, fitted.y + fitted.height);
  const RECT destination{std::lround(left), std::lround(top), std::lround(right), std::lround(bottom)};
  if (destination.right <= destination.left || destination.bottom <= destination.top) {
    return {};
  }
  const MFVideoNormalizedRect crop{
      fitted.x >= 0 ? 0.0F : std::clamp((left - fitted.x) / fitted.width, 0.0F, 1.0F),
      fitted.y >= 0 ? 0.0F : std::clamp((top - fitted.y) / fitted.height, 0.0F, 1.0F),
      fitted.x + fitted.width <= bounds.width ? 1.0F : std::clamp((right - fitted.x) / fitted.width, 0.0F, 1.0F),
      fitted.y + fitted.height <= bounds.height ? 1.0F : std::clamp((bottom - fitted.y) / fitted.height, 0.0F, 1.0F)};
  return WindowsVideoRectangles{crop, destination};
}

std::shared_ptr<PlayerBackend> CreateWindowsPlayer(MediaPlayerOptions options = {});

} // namespace huxerui::media::detail
