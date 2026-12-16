#pragma once

#include "backend.h"

namespace huxerui::media::detail {

/// Payload transport shared by the Java (Android) and JavaScript (Web) player implementations.
class ChannelPlayer : public PlayerBackend, public std::enable_shared_from_this<ChannelPlayer> {
public:
  explicit ChannelPlayer(PlatformChannel channel, MediaPlayerOptions options = {});

  ~ChannelPlayer() override;

  void Connect();

  void Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) override;

  void Clear() noexcept override;

  void Play() override;

  void Pause() override;

  void Seek(MediaTime position, MediaSeekMode mode, std::uint64_t seek_id) override;

  void SetVolume(double volume, bool muted) override;

  void SetPlaybackRate(double rate) override;

  void SetAudioPolicy(MediaAudioPolicy policy) override;

  void Poll() override;

  std::uint64_t Identity() const noexcept { return identity_; }

protected:
  void Invoke(std::string method, PlatformPayload::Object arguments = {});

  virtual void OnEventReceived(const PlayerEvent&) {}

  PlatformChannel channel_;
  MediaPlayerOptions options_;
  std::uint64_t generation_ = 0;

private:
  void Receive(const PlatformPayload& payload);

  std::uint64_t identity_ = 0;
};

} // namespace huxerui::media::detail
