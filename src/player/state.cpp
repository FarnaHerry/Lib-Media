#include "state.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace huxerui::media {

namespace {

bool SameProgressValues(const MediaPlaybackProgress& lhs, const MediaPlaybackProgress& rhs) {
  return lhs.position == rhs.position && lhs.duration == rhs.duration && lhs.buffered_ranges == rhs.buffered_ranges;
}

} // namespace

MediaPlayer::Impl::Impl(Post post, PollStarter poll_starter, MediaPlayerOptions options)
    : options(std::move(options)),
      post(std::move(post)),
      poll_starter_(std::move(poll_starter)),
      owner_(std::this_thread::get_id()) {
  status.audio_policy = this->options.audio_policy;
  published_status_ = status;
}

MediaPlayer::Impl::~Impl() {
  Detach();
}

void MediaPlayer::Impl::CheckThread() const {
  if (owner_ != std::this_thread::get_id()) {
    throw std::logic_error("HuxerUI media player requires its owning UI thread");
  }
}

void MediaPlayer::Impl::Attach(std::shared_ptr<detail::PlayerBackend> value) {
  CheckThread();
  if (backend) {
    throw std::logic_error("HuxerUI media player is already open");
  }
  backend = std::move(value);
  const auto epoch = ++attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  backend->emit = [weak, epoch, dispatch = post](detail::PlayerEvent event) {
    dispatch([weak, epoch, event = std::move(event)]() mutable {
      if (auto state = weak.lock(); state && state->backend && state->attachment == epoch) {
        state->Receive(std::move(event));
      }
    });
  };
  backend->SetVolume(status.volume, status.muted);
  backend->SetPlaybackRate(status.playback_rate);
  backend->SetAudioPolicy(status.audio_policy);
  Publish(true);
}

void MediaPlayer::Impl::Detach() noexcept {
  StopPolling();
  ++attachment;
  ++generation;
  if (backend) {
    backend->emit = {};
    backend->Clear();
    backend.reset();
  }
  source.reset();
  active_seek = 0;
  pending_seek.reset();
  loop_reported = false;
  loop_restart = false;
  status = {};
  status.audio_policy = options.audio_policy;
  progress = {};
  texture.reset();
  published_status_ = status;
  published_progress_ = progress;
  if (observed_status.IsValid()) {
    try {
      observed_status = status;
    } catch (...) {
    }
  }
  if (observed_texture.IsValid()) {
    try {
      observed_texture = std::shared_ptr<ExternalTexture>{};
    } catch (...) {
    }
  }
}

void MediaPlayer::Impl::ResetSource(bool clear_backend) {
  ++generation;
  if (clear_backend && backend) {
    backend->Clear();
  }
  source.reset();
  const auto volume = status.volume;
  const auto muted = status.muted;
  const auto looping = status.looping;
  const auto playback_rate = status.playback_rate;
  const auto audio_policy = status.audio_policy;
  status = {};
  status.volume = volume;
  status.muted = muted;
  status.looping = looping;
  status.playback_rate = playback_rate;
  status.audio_policy = audio_policy;
  progress = {};
  texture.reset();
  active_seek = 0;
  pending_seek.reset();
  loop_reported = false;
  loop_restart = false;
  if (observed_texture.IsValid()) {
    observed_texture = std::shared_ptr<ExternalTexture>{};
  }
}

void MediaPlayer::Impl::StopPolling() noexcept {
  polling_active = false;
  if (auto stop = std::exchange(stop_polling_, {})) {
    try {
      stop();
    } catch (...) {
    }
  }
}

void MediaPlayer::Impl::UpdatePolling() {
  const bool want_polling = backend && source &&
                            (status.phase == MediaPlaybackPhase::Playing ||
                             status.phase == MediaPlaybackPhase::Preparing ||
                             (status.phase == MediaPlaybackPhase::Ready && status.play_when_ready) ||
                             status.is_buffering);
  if (want_polling == polling_active) {
    return;
  }
  if (!want_polling) {
    StopPolling();
    return;
  }
  polling_active = true;
  if (poll_starter_) {
    stop_polling_ = poll_starter_(weak_from_this());
  }
}

MediaTime MediaPlayer::Impl::EstimatedPosition() const {
  if (status.phase != MediaPlaybackPhase::Playing || status.is_buffering || status.is_seeking ||
      progress.sampled_at == std::chrono::steady_clock::time_point{}) {
    return progress.position;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - progress.sampled_at).count();
  double estimated = progress.position.count() + std::max(0.0, elapsed) * status.playback_rate;
  if (progress.duration) {
    estimated = std::min(estimated, progress.duration->count());
  }
  return MediaTime(std::max(0.0, estimated));
}

void MediaPlayer::Impl::NotifyStatus() {
  const auto notification = ++status_notification_;
  const auto current_attachment = attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  std::vector<std::uint64_t> subscriptions;
  subscriptions.reserve(status_handlers.size());
  for (const auto& [id, handler] : status_handlers) {
    subscriptions.push_back(id);
  }
  if (subscriptions.empty()) {
    return;
  }
  post([weak, notification, current_attachment, subscriptions = std::move(subscriptions)] {
    for (auto id : subscriptions) {
      auto state = weak.lock();
      if (!state || !state->backend || state->attachment != current_attachment ||
          state->status_notification_ != notification) {
        return;
      }
      if (auto found = state->status_handlers.find(id); found != state->status_handlers.end()) {
        auto handler = found->second;
        const auto snapshot = state->status;
        handler(snapshot);
      }
    }
  });
}

void MediaPlayer::Impl::NotifyProgress() {
  const auto notification = ++progress_notification_;
  const auto current_generation = generation;
  const auto current_attachment = attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  std::vector<std::uint64_t> subscriptions;
  subscriptions.reserve(progress_handlers.size());
  for (const auto& [id, handler] : progress_handlers) {
    subscriptions.push_back(id);
  }
  if (subscriptions.empty()) {
    return;
  }
  post([weak, notification, current_generation, current_attachment, subscriptions = std::move(subscriptions)] {
    for (auto id : subscriptions) {
      auto state = weak.lock();
      if (!state || !state->backend || state->generation != current_generation ||
          state->attachment != current_attachment || state->progress_notification_ != notification) {
        return;
      }
      if (auto found = state->progress_handlers.find(id); found != state->progress_handlers.end()) {
        auto handler = found->second;
        const auto current = state->progress;
        handler(current);
      }
    }
  });
}

void MediaPlayer::Impl::NotifyFirstFrame() {
  const auto current_generation = generation;
  const auto current_attachment = attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  std::vector<std::uint64_t> subscriptions;
  subscriptions.reserve(first_frame_handlers.size());
  for (const auto& [id, handler] : first_frame_handlers) {
    subscriptions.push_back(id);
  }
  if (subscriptions.empty()) {
    return;
  }
  post([weak, current_generation, current_attachment, subscriptions = std::move(subscriptions)] {
    for (auto id : subscriptions) {
      auto state = weak.lock();
      if (!state || !state->backend || state->generation != current_generation ||
          state->attachment != current_attachment) {
        return;
      }
      if (auto found = state->first_frame_handlers.find(id); found != state->first_frame_handlers.end()) {
        auto handler = found->second;
        handler();
      }
    }
  });
}

void MediaPlayer::Impl::Publish(bool force_progress) {
  std::shared_ptr<ExternalTexture> next_texture;
  if (backend && status.first_frame_rendered) {
    next_texture = backend->Texture();
  }
  if (next_texture != texture) {
    texture = std::move(next_texture);
    if (observed_texture.IsValid()) {
      observed_texture = texture;
    }
  }
  if (status != published_status_) {
    published_status_ = status;
    if (observed_status.IsValid()) {
      observed_status = status;
    }
    NotifyStatus();
  }
  if (force_progress || !SameProgressValues(published_progress_, progress)) {
    published_progress_ = progress;
    NotifyProgress();
  }
  UpdatePolling();
}

void MediaPlayer::Impl::Report(MediaError error) {
  if (error.fatal) {
    if (status.phase == MediaPlaybackPhase::Failed) {
      return;
    }
    status.phase = MediaPlaybackPhase::Failed;
    status.error = error;
    status.play_when_ready = false;
    status.is_buffering = false;
    status.is_seeking = false;
    active_seek = 0;
    pending_seek.reset();
    if (backend) {
      backend->Pause();
    }
  }
  Publish();
  const auto current_generation = generation;
  const auto current_attachment = attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  std::vector<std::uint64_t> subscriptions;
  subscriptions.reserve(error_handlers.size());
  for (const auto& [id, handler] : error_handlers) {
    subscriptions.push_back(id);
  }
  if (subscriptions.empty()) {
    return;
  }
  post([weak, current_generation, current_attachment, subscriptions = std::move(subscriptions), error] {
    for (auto id : subscriptions) {
      auto state = weak.lock();
      if (!state || !state->backend || state->generation != current_generation ||
          state->attachment != current_attachment) {
        return;
      }
      if (auto found = state->error_handlers.find(id); found != state->error_handlers.end()) {
        auto handler = found->second;
        handler(error);
      }
    }
  });
}

void MediaPlayer::Impl::CheckLoop() {
  if (status.looping && !loop_reported && status.seekability == MediaSeekability::NotSeekable) {
    loop_reported = true;
    Report({MediaErrorCode::Unsupported, "HuxerUI media source does not support looping", {}, false});
  }
}

void MediaPlayer::Impl::StartSeek(MediaTime position, MediaSeekMode mode) {
  status.is_seeking = true;
  if (active_seek) {
    pending_seek = std::make_pair(position, mode);
    return;
  }
  active_seek = ++seek_serial;
  backend->Seek(position, mode, active_seek);
}

void MediaPlayer::Impl::FinishEnded() {
  if (status.phase == MediaPlaybackPhase::Ended) {
    return;
  }
  status.phase = MediaPlaybackPhase::Ended;
  status.play_when_ready = false;
  status.is_buffering = false;
  Publish(true);
  const auto current_generation = generation;
  const auto current_attachment = attachment;
  std::weak_ptr<Impl> weak = shared_from_this();
  std::vector<std::uint64_t> subscriptions;
  subscriptions.reserve(ended_handlers.size());
  for (const auto& [id, handler] : ended_handlers) {
    subscriptions.push_back(id);
  }
  if (subscriptions.empty()) {
    return;
  }
  post([weak, current_generation, current_attachment, subscriptions = std::move(subscriptions)] {
    for (auto id : subscriptions) {
      auto state = weak.lock();
      if (!state || !state->backend || state->generation != current_generation ||
          state->attachment != current_attachment) {
        return;
      }
      if (auto found = state->ended_handlers.find(id); found != state->ended_handlers.end()) {
        auto handler = found->second;
        handler();
      }
    }
  });
}

void MediaPlayer::Impl::Receive(detail::PlayerEvent event) {
  CheckThread();
  if (!backend || !source || event.generation != generation || status.phase == MediaPlaybackPhase::Failed) {
    return;
  }
  if (event.kind == detail::PlayerEventKind::Error) {
    const bool failed_loop = event.error.code == MediaErrorCode::SeekFailed && loop_restart && !event.error.fatal;
    if (event.error.code == MediaErrorCode::SeekFailed) {
      if (event.seek_id && event.seek_id != active_seek) {
        return;
      }
      active_seek = 0;
      pending_seek.reset();
      status.is_seeking = false;
      loop_restart = false;
    }
    if (event.error.code == MediaErrorCode::PlaybackNotAllowed) {
      status.play_when_ready = false;
      status.phase = MediaPlaybackPhase::Paused;
    }
    Report(std::move(event.error));
    if (failed_loop) {
      FinishEnded();
    }
    return;
  }
  if (event.kind == detail::PlayerEventKind::Seeked && event.seek_id != active_seek) {
    return;
  }
  if (event.kind == detail::PlayerEventKind::Seeked) {
    active_seek = 0;
    if (pending_seek) {
      const auto [next_pos, next_mode] = *pending_seek;
      pending_seek.reset();
      StartSeek(next_pos, next_mode);
      return;
    }
    status.is_seeking = false;
  }
  if (!status.is_seeking) {
    progress.position = event.snapshot.progress.position;
    progress.sampled_at = event.snapshot.progress.sampled_at != std::chrono::steady_clock::time_point{}
                              ? event.snapshot.progress.sampled_at
                              : std::chrono::steady_clock::now();
  }
  progress.duration = event.snapshot.progress.duration;
  progress.buffered_ranges = std::move(event.snapshot.progress.buffered_ranges);
  status.duration = progress.duration;
  status.seekability = event.snapshot.seekability;
  status.has_audio = event.snapshot.has_audio;
  status.has_video = event.snapshot.has_video;
  status.video_size = event.snapshot.video_size;
  status.is_buffering = event.snapshot.buffering;

  bool emit_first_frame = false;
  switch (event.kind) {
  case detail::PlayerEventKind::Ready:
    if (status.phase != MediaPlaybackPhase::Preparing) {
      break;
    }
    status.phase = MediaPlaybackPhase::Ready;
    if (status.play_when_ready) {
      backend->Play();
    }
    break;
  case detail::PlayerEventKind::FirstFrame:
    if (!status.first_frame_rendered) {
      status.first_frame_rendered = true;
      emit_first_frame = true;
    }
    break;
  case detail::PlayerEventKind::Playing:
    if (status.play_when_ready) {
      status.phase = MediaPlaybackPhase::Playing;
    }
    break;
  case detail::PlayerEventKind::Paused:
    if (!status.play_when_ready && status.phase != MediaPlaybackPhase::Ended) {
      status.phase = MediaPlaybackPhase::Paused;
    }
    break;
  case detail::PlayerEventKind::Seeked:
    if (status.phase == MediaPlaybackPhase::Ended) {
      status.phase = MediaPlaybackPhase::Paused;
    }
    if (loop_restart || status.play_when_ready) {
      loop_restart = false;
      backend->Play();
    }
    break;
  case detail::PlayerEventKind::Interrupted:
    if (status.play_when_ready) {
      status.phase = MediaPlaybackPhase::Interrupted;
    }
    break;
  case detail::PlayerEventKind::Ended: {
    if (status.is_seeking || status.phase == MediaPlaybackPhase::Ended) {
      return;
    }
    if (status.looping && status.play_when_ready && status.seekability == MediaSeekability::Seekable &&
        status.duration) {
      loop_restart = true;
      StartSeek(MediaTime{}, MediaSeekMode::Default);
      Publish();
      return;
    }
    FinishEnded();
    return;
  }
  default:
    break;
  }

  CheckLoop();
  Publish(event.kind == detail::PlayerEventKind::Ready || event.kind == detail::PlayerEventKind::Seeked ||
          event.kind == detail::PlayerEventKind::Paused || event.kind == detail::PlayerEventKind::FirstFrame);
  if (emit_first_frame) {
    NotifyFirstFrame();
  }
}

void MediaPlayer::Impl::Poll() {
  CheckThread();
  if (backend && source && status.phase != MediaPlaybackPhase::Failed) {
    backend->Poll();
  }
}

} // namespace huxerui::media
