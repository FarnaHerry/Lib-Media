#include <huxerui/media_player.h>

#include "cache/backend.h"
#include "library/backend.h"
#include "player/state.h"
#include "player/video_geometry.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <huxerui/task.h>

namespace huxerui::media {

namespace {

bool HasControlChars(std::string_view text) {
  return std::any_of(text.begin(), text.end(), [](unsigned char c) { return c == 0 || c == '\r' || c == '\n'; });
}

detail::PlayerImpl::PollStarter MakePollStarter(TaskScope tasks) {
  return [tasks](std::weak_ptr<detail::PlayerImpl> weak) -> std::function<void()> {
    auto handle = tasks.Launch([weak]() -> Task<void> {
      for (;;) {
        co_await Delay(std::chrono::milliseconds(250));
        auto current = weak.lock();
        if (!current || !current->backend || !current->polling_active) {
          co_return;
        }
        current->Poll();
      }
    });
    return [handle]() mutable { handle.Cancel(); };
  };
}

} // namespace

MediaSource::MediaSource(File file) : value_(std::move(file)) {}

MediaSource::MediaSource(FileReference reference) : value_(std::move(reference)) {}

MediaSource::MediaSource(MediaHttpSource source) : value_(std::move(source)) {
  const auto& http = std::get<MediaHttpSource>(value_);
  const auto uri = Uri::Parse(http.url);
  std::string scheme = uri ? std::string(uri->Scheme()) : std::string{};
  std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (!uri || (scheme != "http" && scheme != "https") || !uri->Authority() || uri->Authority()->empty()) {
    throw std::invalid_argument("HuxerUI media source requires an absolute HTTP or HTTPS URL");
  }
  for (const auto& [name, value] : http.headers) {
    const bool valid_name = !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
             std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
    });
    if (!valid_name || HasControlChars(value)) {
      throw std::invalid_argument("HuxerUI media HTTP header is malformed");
    }
  }
  if (HasControlChars(http.cache_key)) {
    throw std::invalid_argument("HuxerUI media cache key must not contain control characters");
  }
  if (HasControlChars(http.mime_type)) {
    throw std::invalid_argument("HuxerUI media MIME type must not contain control characters");
  }
}

MediaPlayer MediaPlayer::Create(MediaPlayerOptions options) {
  auto tasks = UseApplicationTaskScope();
  auto impl = std::make_shared<Impl>(
      [tasks](std::function<void()> callback) { tasks.Post(std::move(callback)); }, MakePollStarter(tasks), options);
  impl->observed_status = State<MediaPlayerStatus>(impl->status);
  impl->observed_texture = State<std::shared_ptr<ExternalTexture>>(std::shared_ptr<ExternalTexture>{});
  impl->Attach(OpenPlatformModule<std::shared_ptr<detail::PlayerBackend>, MediaPlayerOptions>(detail::player_type,
                                                                                              std::move(options)));
  return MediaPlayer(std::move(impl));
}

bool MediaPlayer::IsOpen() const noexcept {
  return impl_ && static_cast<bool>(impl_->backend);
}

void MediaPlayer::Close() const noexcept {
  if (!impl_) {
    return;
  }
  impl_->Detach();
}

MediaPlayerStatus MediaPlayer::Status() const {
  if (!impl_) {
    return {};
  }
  impl_->CheckThread();
  if (!impl_->observed_status.IsValid()) {
    return impl_->status;
  }
  MediaPlayerStatus snapshot = impl_->observed_status;
  return snapshot;
}

MediaPlaybackProgress MediaPlayer::Progress() const {
  if (!impl_) {
    return {};
  }
  impl_->CheckThread();
  return impl_->progress;
}

MediaTime MediaPlayer::EstimatedPosition() const {
  if (!impl_) {
    return {};
  }
  impl_->CheckThread();
  return impl_->EstimatedPosition();
}

std::shared_ptr<ExternalTexture> MediaPlayer::VideoTexture() const {
  if (!impl_) {
    return {};
  }
  impl_->CheckThread();
  if (!impl_->observed_texture.IsValid()) {
    return impl_->texture;
  }
  std::shared_ptr<ExternalTexture> current = impl_->observed_texture;
  return current;
}

bool MediaPlayer::Prepare(MediaSource source, MediaPrepareOptions options) const {
  if (!std::isfinite(options.start_position.count()) || options.start_position.count() < 0.0) {
    throw std::invalid_argument("HuxerUI media start position must be finite and nonnegative");
  }
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->ResetSource(false);
  impl_->source = std::move(source);
  impl_->status.phase = MediaPlaybackPhase::Preparing;
  impl_->Publish(true);
  impl_->backend->Prepare(*impl_->source, options, impl_->generation);
  return true;
}

bool MediaPlayer::Clear() const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  if (!impl_->source && impl_->status.phase == MediaPlaybackPhase::Empty) {
    return true;
  }
  impl_->ResetSource(true);
  impl_->Publish(true);
  return true;
}

bool MediaPlayer::Play() const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  auto& status = impl_->status;
  if (!IsOpen() || status.phase == MediaPlaybackPhase::Empty || status.phase == MediaPlaybackPhase::Failed) {
    return false;
  }
  if (status.play_when_ready && status.phase != MediaPlaybackPhase::Interrupted) {
    return true;
  }
  if (status.phase == MediaPlaybackPhase::Ended &&
      (status.seekability != MediaSeekability::Seekable || !status.duration)) {
    return false;
  }
  status.play_when_ready = true;
  if (status.phase == MediaPlaybackPhase::Ended) {
    impl_->StartSeek(MediaTime{}, MediaSeekMode::Default);
  } else if (status.phase != MediaPlaybackPhase::Preparing && !status.is_seeking) {
    impl_->backend->Play();
  }
  impl_->Publish();
  return true;
}

bool MediaPlayer::Pause() const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  auto& status = impl_->status;
  if (!IsOpen() || status.phase == MediaPlaybackPhase::Empty || status.phase == MediaPlaybackPhase::Failed) {
    return false;
  }
  if (!status.play_when_ready) {
    return true;
  }
  status.play_when_ready = false;
  impl_->loop_restart = false;
  if (status.phase != MediaPlaybackPhase::Preparing) {
    impl_->backend->Pause();
  }
  impl_->Publish(true);
  return true;
}

bool MediaPlayer::SeekTo(MediaTime position, MediaSeekMode mode) const {
  if (!std::isfinite(position.count()) || position.count() < 0.0) {
    throw std::invalid_argument("HuxerUI media seek time must be finite and nonnegative");
  }
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  auto& status = impl_->status;
  if (!IsOpen() || status.phase == MediaPlaybackPhase::Failed || status.phase == MediaPlaybackPhase::Preparing ||
      status.seekability != MediaSeekability::Seekable) {
    return false;
  }
  if (status.duration) {
    position = std::min(position, *status.duration);
  }
  impl_->StartSeek(position, mode);
  impl_->Publish();
  return true;
}

bool MediaPlayer::SetPlaybackRate(double rate) const {
  if (!std::isfinite(rate) || rate <= 0.0 || rate > 4.0) {
    throw std::invalid_argument("HuxerUI media playback rate must be finite and in (0, 4]");
  }
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->status.playback_rate = rate;
  impl_->backend->SetPlaybackRate(rate);
  impl_->Publish();
  return true;
}

bool MediaPlayer::SetVolume(double volume) const {
  if (!std::isfinite(volume) || volume < 0.0 || volume > 1.0) {
    throw std::invalid_argument("HuxerUI media volume must be in [0, 1]");
  }
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->status.volume = volume;
  impl_->backend->SetVolume(volume, impl_->status.muted);
  impl_->Publish();
  return true;
}

bool MediaPlayer::SetMuted(bool muted) const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->status.muted = muted;
  impl_->backend->SetVolume(impl_->status.volume, muted);
  impl_->Publish();
  return true;
}

bool MediaPlayer::SetLooping(bool looping) const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->status.looping = looping;
  if (!looping) {
    impl_->loop_reported = false;
  }
  impl_->CheckLoop();
  impl_->Publish();
  return true;
}

bool MediaPlayer::SetAudioPolicy(MediaAudioPolicy policy) const {
  if (!impl_) {
    return false;
  }
  impl_->CheckThread();
  if (!IsOpen()) {
    return false;
  }
  impl_->status.audio_policy = policy;
  impl_->backend->SetAudioPolicy(policy);
  impl_->Publish();
  return true;
}

MediaSubscription MediaPlayer::SubscribeStatus(std::function<void(const MediaPlayerStatus&)> handler) const {
  if (!handler) {
    throw std::invalid_argument("HuxerUI media status handler must not be empty");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media player handle is empty");
  }
  impl_->CheckThread();
  const auto id = ++impl_->next_subscription;
  impl_->status_handlers.emplace(id, std::move(handler));
  std::weak_ptr<Impl> weak = impl_;
  impl_->post([weak, id] {
    if (auto impl = weak.lock(); impl && impl->backend) {
      if (auto found = impl->status_handlers.find(id); found != impl->status_handlers.end()) {
        auto current = found->second;
        const auto snapshot = impl->status;
        current(snapshot);
      }
    }
  });
  return MediaSubscription([weak, id] {
    if (auto impl = weak.lock()) {
      impl->status_handlers.erase(id);
    }
  });
}

MediaSubscription MediaPlayer::SubscribeProgress(std::function<void(const MediaPlaybackProgress&)> handler) const {
  if (!handler) {
    throw std::invalid_argument("HuxerUI media progress handler must not be empty");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media player handle is empty");
  }
  impl_->CheckThread();
  const auto id = ++impl_->next_subscription;
  impl_->progress_handlers.emplace(id, std::move(handler));
  std::weak_ptr<Impl> weak = impl_;
  impl_->post([weak, id] {
    if (auto impl = weak.lock(); impl && impl->backend) {
      if (auto found = impl->progress_handlers.find(id); found != impl->progress_handlers.end()) {
        auto current = found->second;
        const auto current_progress = impl->progress;
        current(current_progress);
      }
    }
  });
  return MediaSubscription([weak, id] {
    if (auto impl = weak.lock()) {
      impl->progress_handlers.erase(id);
    }
  });
}

MediaSubscription MediaPlayer::SubscribeFirstFrame(std::function<void()> handler) const {
  if (!handler) {
    throw std::invalid_argument("HuxerUI media first-frame handler must not be empty");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media player handle is empty");
  }
  impl_->CheckThread();
  const auto id = ++impl_->next_subscription;
  impl_->first_frame_handlers.emplace(id, std::move(handler));
  std::weak_ptr<Impl> weak = impl_;
  return MediaSubscription([weak, id] {
    if (auto impl = weak.lock()) {
      impl->first_frame_handlers.erase(id);
    }
  });
}

MediaSubscription MediaPlayer::SubscribeEnded(std::function<void()> handler) const {
  if (!handler) {
    throw std::invalid_argument("HuxerUI media ended handler must not be empty");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media player handle is empty");
  }
  impl_->CheckThread();
  const auto id = ++impl_->next_subscription;
  impl_->ended_handlers.emplace(id, std::move(handler));
  std::weak_ptr<Impl> weak = impl_;
  return MediaSubscription([weak, id] {
    if (auto impl = weak.lock()) {
      impl->ended_handlers.erase(id);
    }
  });
}

MediaSubscription MediaPlayer::SubscribeError(std::function<void(const MediaError&)> handler) const {
  if (!handler) {
    throw std::invalid_argument("HuxerUI media error handler must not be empty");
  }
  if (!impl_) {
    throw std::logic_error("HuxerUI media player handle is empty");
  }
  impl_->CheckThread();
  const auto id = ++impl_->next_subscription;
  impl_->error_handlers.emplace(id, std::move(handler));
  std::weak_ptr<Impl> weak = impl_;
  return MediaSubscription([weak, id] {
    if (auto impl = weak.lock()) {
      impl->error_handlers.erase(id);
    }
  });
}

MediaPlayer UseMediaPlayer(MediaPlayerOptions options) {
  auto tasks = UseTaskScope();
  auto observed_status = UseState(MediaPlayerStatus{.audio_policy = options.audio_policy});
  auto observed_texture = UseState(std::shared_ptr<ExternalTexture>{});
  auto retained = UseState(std::make_shared<detail::PlayerImpl>(
      [tasks](std::function<void()> callback) { tasks.Post(std::move(callback)); }, MakePollStarter(tasks), options));
  std::shared_ptr<detail::PlayerImpl> impl = retained;
  impl->observed_status = observed_status;
  impl->observed_texture = observed_texture;
  Lifecycle(
      [impl, options] {
        impl->Attach(OpenPlatformModule<std::shared_ptr<detail::PlayerBackend>, MediaPlayerOptions>(
            detail::player_type, options));
        return [impl] { impl->Detach(); };
      },
      impl);
  return detail::InternalAccess::WrapPlayer(std::move(impl));
}

View VideoSurface(MediaPlayer player, VideoSurfaceProperties properties) {
  detail::ValidateVideoProperties(properties);
  return Scope([player, properties] {
    const auto status = player.Status();
    const auto texture = player.VideoTexture();
    return Canvas([texture, video_size = status.video_size, properties](PaintContext& paint, Size size) {
      if (!texture) {
        return;
      }
      const Size source_size = video_size.value_or(texture->IntrinsicSize());
      paint.PushClip({0.0F, 0.0F, size.width, size.height});
      paint.DrawImage(texture, detail::FitVideo(source_size, size, properties));
      paint.PopClip();
    });
  });
}

void Install(ApplicationContext& context) {
  detail::InstallPlatform(context);
  detail::InstallMediaCache(context);
  detail::InstallMediaLibrary(context);
}

} // namespace huxerui::media
