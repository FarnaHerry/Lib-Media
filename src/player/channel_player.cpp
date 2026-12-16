#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)

#include "channel_player.h"
#include "state.h"

#include <atomic>
#include <cmath>

namespace huxerui::media::detail {

namespace {

MediaErrorCode ErrorCode(std::string_view code) {
  if (code == "notFound") {
    return MediaErrorCode::NotFound;
  }
  if (code == "permissionDenied") {
    return MediaErrorCode::PermissionDenied;
  }
  if (code == "invalidSource") {
    return MediaErrorCode::InvalidSource;
  }
  if (code == "unsupported") {
    return MediaErrorCode::Unsupported;
  }
  if (code == "network") {
    return MediaErrorCode::Network;
  }
  if (code == "decode") {
    return MediaErrorCode::Decode;
  }
  if (code == "output") {
    return MediaErrorCode::Output;
  }
  if (code == "playbackNotAllowed") {
    return MediaErrorCode::PlaybackNotAllowed;
  }
  if (code == "seekFailed") {
    return MediaErrorCode::SeekFailed;
  }
  return MediaErrorCode::Unknown;
}

double Time(const PlatformPayload& payload) {
  const double value = payload.AsDouble();
  if (!std::isfinite(value) || value < 0) {
    throw std::invalid_argument("HuxerUI platform media time is invalid");
  }
  return value;
}

std::string BufferProfileName(MediaBufferProfile profile) {
  return profile == MediaBufferProfile::FastStart ? "fastStart" : "default";
}

std::string AudioPolicyName(MediaAudioPolicy policy) {
  switch (policy) {
  case MediaAudioPolicy::ExclusiveWhenAudible:
    return "exclusiveWhenAudible";
  case MediaAudioPolicy::Mix:
    return "mix";
  case MediaAudioPolicy::NeverFocus:
    return "neverFocus";
  }
  return "exclusiveWhenAudible";
}

std::string SeekModeName(MediaSeekMode mode) {
  switch (mode) {
  case MediaSeekMode::Default:
    return "default";
  case MediaSeekMode::Fast:
    return "fast";
  case MediaSeekMode::Exact:
    return "exact";
  }
  return "default";
}

} // namespace

ChannelPlayer::ChannelPlayer(PlatformChannel channel, MediaPlayerOptions options)
    : channel_(std::move(channel)), options_(std::move(options)) {
  static std::atomic<std::uint64_t> next_identity{1};
  identity_ = next_identity++;
}

ChannelPlayer::~ChannelPlayer() {
  channel_.Close();
}

void ChannelPlayer::Connect() {
  std::weak_ptr<ChannelPlayer> weak = shared_from_this();
  channel_.On("media", [weak](const PlatformPayload& payload) {
    if (auto self = weak.lock()) {
      try {
        self->Receive(payload);
      } catch (const std::exception&) {
        if (self->emit) {
          self->emit({.generation = self->generation_,
                      .kind = PlayerEventKind::Error,
                      .error = {MediaErrorCode::Decode, "HuxerUI platform media event is malformed", {}, true}});
        }
      }
    }
  });
  PlatformPayload::Object init{
      {"identity", identity_},
      {"bufferProfile", BufferProfileName(options_.buffer_profile)},
      {"audioPolicy", AudioPolicyName(options_.audio_policy)},
  };
  if (options_.cache && options_.cache->IsValid()) {
    const auto cfg = options_.cache->Config();
    init.emplace("cacheDir", cfg.directory);
    init.emplace("cacheMaxBytes", static_cast<std::int64_t>(cfg.max_bytes));
  } else {
    init.emplace("cacheDir", PlatformPayload{});
    init.emplace("cacheMaxBytes", PlatformPayload{});
  }
  Invoke("initialize", std::move(init));
}

void ChannelPlayer::Invoke(std::string method, PlatformPayload::Object arguments) {
  const auto generation = generation_;
  arguments.emplace("generation", generation);
  std::weak_ptr<ChannelPlayer> weak = shared_from_this();
  channel_.Invoke<std::monostate>(
      std::move(method), PlatformPayload(std::move(arguments)),
      [weak, generation](PlatformResult<std::monostate> result) {
        if (auto error = std::get_if<PlatformError>(&result)) {
          if (auto self = weak.lock(); self && self->emit && self->generation_ == generation) {
            self->emit({.generation = generation,
                        .kind = PlayerEventKind::Error,
                        .error = {MediaErrorCode::Output, "HuxerUI platform media command failed", error->code, true}});
          }
        }
      });
}

void ChannelPlayer::Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) {
  generation_ = generation;
  PlatformPayload::Object fields;
  PlatformPayload::Object headers;
  const auto& input = InternalAccess::Source(source);
  if (const auto* http = std::get_if<MediaHttpSource>(&input)) {
    fields.emplace("kind", "http");
    fields.emplace("value", http->url);
    for (const auto& [name, value] : http->headers) {
      headers.emplace(name, value);
    }
    fields.emplace("cacheKey", http->cache_key);
    fields.emplace("mimeType", http->mime_type);
  } else if (const auto* file = std::get_if<File>(&input)) {
    fields.emplace("kind", "file");
    fields.emplace("value", file->ToUri().ToString());
    fields.emplace("cacheKey", std::string{});
    fields.emplace("mimeType", std::string{});
  } else {
    fields.emplace("kind", "reference");
    fields.emplace("value", std::get<FileReference>(input));
    fields.emplace("cacheKey", std::string{});
    fields.emplace("mimeType", std::string{});
  }
  fields.emplace("headers", PlatformPayload(std::move(headers)));
  fields.emplace("startPosition", options.start_position.count());
  fields.emplace("useCache", options.use_cache);
  Invoke("prepare", std::move(fields));
}

void ChannelPlayer::Clear() noexcept {
  if (channel_.IsOpen()) {
    Invoke("clear");
  }
}

void ChannelPlayer::Play() {
  Invoke("play");
}

void ChannelPlayer::Pause() {
  Invoke("pause");
}

void ChannelPlayer::Seek(MediaTime position, MediaSeekMode mode, std::uint64_t seek_id) {
  Invoke("seek", {{"position", position.count()}, {"mode", SeekModeName(mode)}, {"seekId", seek_id}});
}

void ChannelPlayer::SetVolume(double volume, bool muted) {
  Invoke("volume", {{"volume", volume}, {"muted", muted}});
}

void ChannelPlayer::SetPlaybackRate(double rate) {
  Invoke("rate", {{"rate", rate}});
}

void ChannelPlayer::SetAudioPolicy(MediaAudioPolicy policy) {
  Invoke("audioPolicy", {{"audioPolicy", AudioPolicyName(policy)}});
}

void ChannelPlayer::Poll() {
  Invoke("poll");
}

void ChannelPlayer::Receive(const PlatformPayload& payload) {
  if (!emit) {
    return;
  }
  const auto& fields = payload.AsObject();
  PlayerEvent event;
  event.generation = static_cast<std::uint64_t>(fields.at("generation").AsInteger());
  if (event.generation != generation_) {
    return;
  }
  const auto kind = fields.at("kind").AsString();
  if (kind == "error") {
    event.kind = PlayerEventKind::Error;
    event.error = {ErrorCode(fields.at("code").AsString()), std::string(fields.at("message").AsString()),
                   std::string(fields.at("platformCode").AsString()), fields.at("fatal").AsBoolean()};
    event.seek_id = static_cast<std::uint64_t>(fields.at("seekId").AsInteger());
    emit(std::move(event));
    return;
  }
  if (kind == "ready") {
    event.kind = PlayerEventKind::Ready;
  } else if (kind == "firstFrame") {
    event.kind = PlayerEventKind::FirstFrame;
  } else if (kind == "playing") {
    event.kind = PlayerEventKind::Playing;
  } else if (kind == "paused") {
    event.kind = PlayerEventKind::Paused;
  } else if (kind == "seeked") {
    event.kind = PlayerEventKind::Seeked;
  } else if (kind == "ended") {
    event.kind = PlayerEventKind::Ended;
  } else if (kind == "interrupted") {
    event.kind = PlayerEventKind::Interrupted;
  } else if (kind != "update") {
    throw std::invalid_argument("HuxerUI platform media event kind is invalid");
  }
  auto& value = event.snapshot;
  value.progress.position = MediaTime(Time(fields.at("position")));
  value.progress.sampled_at = std::chrono::steady_clock::now();
  if (!fields.at("duration").IsNull()) {
    value.progress.duration = MediaTime(Time(fields.at("duration")));
  }
  if (!fields.at("buffered").IsNull()) {
    value.progress.buffered_ranges.emplace();
    for (const auto& range : fields.at("buffered").AsList()) {
      const auto& pair = range.AsList();
      if (pair.size() != 2) {
        throw std::invalid_argument("HuxerUI platform buffered range is invalid");
      }
      const double start = Time(pair[0]);
      const double end = Time(pair[1]);
      if (end < start) {
        throw std::invalid_argument("HuxerUI platform buffered range is reversed");
      }
      value.progress.buffered_ranges->push_back({MediaTime(start), MediaTime(end)});
    }
  }
  if (!fields.at("seekable").IsNull()) {
    value.seekability =
        fields.at("seekable").AsBoolean() ? MediaSeekability::Seekable : MediaSeekability::NotSeekable;
  }
  if (!fields.at("audio").IsNull()) {
    value.has_audio = fields.at("audio").AsBoolean();
  }
  if (!fields.at("video").IsNull()) {
    value.has_video = fields.at("video").AsBoolean();
  }
  if (!fields.at("width").IsNull() && !fields.at("height").IsNull()) {
    const double width = Time(fields.at("width"));
    const double height = Time(fields.at("height"));
    if (width > 0 && height > 0) {
      value.video_size = Size{static_cast<float>(width), static_cast<float>(height)};
    }
  }
  value.buffering = fields.at("buffering").AsBoolean();
  event.seek_id = static_cast<std::uint64_t>(fields.at("seekId").AsInteger());
  OnEventReceived(event);
  emit(std::move(event));
}

} // namespace huxerui::media::detail
#endif
