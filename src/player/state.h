#pragma once

#include "backend.h"
#include "internal_access.h"

#include <functional>
#include <map>
#include <memory>
#include <thread>

#include <huxerui/state.h>
#include <huxerui/task.h>

namespace huxerui::media {

class MediaPlayer::Impl : public std::enable_shared_from_this<MediaPlayer::Impl> {
public:
  using Post = std::function<void(std::function<void()>)>;
  using PollStarter = std::function<std::function<void()>(std::weak_ptr<Impl>)>;

  explicit Impl(Post post, PollStarter poll_starter = {}, MediaPlayerOptions options = {});

  ~Impl();

  void CheckThread() const;

  void Attach(std::shared_ptr<detail::PlayerBackend> value);

  void Detach() noexcept;

  void Receive(detail::PlayerEvent event);

  void Publish(bool force_progress = false);

  void Report(MediaError error);

  void Poll();

  void StartSeek(MediaTime position, MediaSeekMode mode = MediaSeekMode::Default);

  void CheckLoop();

  void ResetSource(bool clear_backend);

  void FinishEnded();

  void UpdatePolling();

  MediaTime EstimatedPosition() const;

  MediaPlayerOptions options;
  MediaPlayerStatus status;
  MediaPlaybackProgress progress;
  State<MediaPlayerStatus> observed_status;
  State<std::shared_ptr<ExternalTexture>> observed_texture;
  std::shared_ptr<ExternalTexture> texture;
  std::shared_ptr<detail::PlayerBackend> backend;
  std::optional<MediaSource> source;
  std::uint64_t generation = 0;
  std::uint64_t attachment = 0;
  std::uint64_t seek_serial = 0;
  std::uint64_t active_seek = 0;
  std::optional<std::pair<MediaTime, MediaSeekMode>> pending_seek;
  bool loop_reported = false;
  bool loop_restart = false;
  bool polling_active = false;
  std::uint64_t next_subscription = 0;
  std::map<std::uint64_t, std::function<void(const MediaPlayerStatus&)>> status_handlers;
  std::map<std::uint64_t, std::function<void(const MediaPlaybackProgress&)>> progress_handlers;
  std::map<std::uint64_t, std::function<void()>> first_frame_handlers;
  std::map<std::uint64_t, std::function<void()>> ended_handlers;
  std::map<std::uint64_t, std::function<void(const MediaError&)>> error_handlers;
  Post post;

private:
  void NotifyStatus();

  void NotifyProgress();

  void NotifyFirstFrame();

  void StopPolling() noexcept;

  PollStarter poll_starter_;
  std::function<void()> stop_polling_;
  std::uint64_t status_notification_ = 0;
  std::uint64_t progress_notification_ = 0;
  std::thread::id owner_;
  MediaPlayerStatus published_status_;
  MediaPlaybackProgress published_progress_;
};

} // namespace huxerui::media
