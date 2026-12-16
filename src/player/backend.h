#pragma once

#include <huxerui/external_texture.h>
#include <huxerui/media_player.h>
#include <huxerui/platform_registry.h>

namespace huxerui::media::detail {

inline constexpr char player_type[] = "huxerui/media/player";

struct PlayerSnapshot {
  MediaPlaybackProgress progress;
  MediaSeekability seekability = MediaSeekability::Unknown;
  std::optional<bool> has_audio;
  std::optional<bool> has_video;
  std::optional<Size> video_size;
  bool buffering = false;
};

enum class PlayerEventKind { Update, Ready, FirstFrame, Playing, Paused, Seeked, Ended, Interrupted, Error };

struct PlayerEvent {
  std::uint64_t generation = 0;
  PlayerEventKind kind = PlayerEventKind::Update;
  PlayerSnapshot snapshot;
  std::uint64_t seek_id = 0;
  MediaError error;
};

/// Implementation-only boundary for platform playback backends.
/// Backends reuse their underlying player engine across Prepare() and Clear() and release it only upon destruction.
class PlayerBackend {
public:
  virtual ~PlayerBackend() = default;

  std::function<void(PlayerEvent)> emit;

  virtual void Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) = 0;

  virtual void Clear() noexcept = 0;

  virtual void Play() = 0;

  virtual void Pause() = 0;

  virtual void Seek(MediaTime position, MediaSeekMode mode, std::uint64_t seek_id) = 0;

  virtual void SetVolume(double volume, bool muted) = 0;

  virtual void SetPlaybackRate(double rate) = 0;

  virtual void SetAudioPolicy(MediaAudioPolicy policy) = 0;

  virtual void Poll() = 0;

  virtual std::shared_ptr<ExternalTexture> Texture() {
    return {};
  }
};

void InstallPlatform(ApplicationContext& context);

} // namespace huxerui::media::detail
