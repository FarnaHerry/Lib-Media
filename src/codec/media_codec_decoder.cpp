#include <huxerui/media_codec.h>

#include "codec/decoder/session.h"
#include "container/container_io.h"

namespace huxerui::media {
namespace {
auto AudioBackend(const AudioDecoderConfig& config) {
#ifdef MEDIA_HAS_ALAC
  if (config.codec == CodecId::Alac) return detail::MakeAlacDecoderBackend;
#endif
  if (config.codec == CodecId::Vorbis) return detail::MakeVorbisDecoderBackend;
#ifdef MEDIA_HAS_OPUS
  if (config.codec == CodecId::Opus && config.initialization_data.size() > 18 && config.initialization_data[18] == std::byte{1})
    return detail::MakeMappedOpusDecoderBackend;
#endif
  if (config.codec == CodecId::Flac && config.output.ChannelCount() > 2)
    return detail::MakeMultichannelFlacDecoderBackend;
  return detail::MakeDecoderBackend;
}

AudioDecoderConfig PlatformAudioConfig(AudioDecoderConfig config) {
  if (config.codec == CodecId::Aac)
    config.initialization_data.resize(detail::AacLcInitialization(config.initialization_data).size());
  return config;
}

auto VideoBackend(const VideoDecoderConfig& config) {
#ifdef MEDIA_HAS_VPX
  if (detail::IsVpx(config.codec) && config.output_storage == VideoStorage::Cpu) {
#ifdef __APPLE__
    if (config.codec == CodecId::Vp8) return detail::MakeVpxDecoderBackend;
#endif
    if (config.acceleration != VideoAcceleration::PreferHardware) return detail::MakeVpxDecoderBackend;
  }
#endif
#ifdef MEDIA_HAS_AOM
  if (config.codec == CodecId::Av1) return detail::MakeAv1DecoderBackend;
#endif
  return detail::MakeDecoderBackend;
}

struct ProbeState : std::enable_shared_from_this<ProbeState> {
  detail::DecoderConfig config;
  std::function<void(CodecResult<void>)> completion;
  std::unique_ptr<detail::DecoderBackend> backend;
#ifndef __EMSCRIPTEN__
  std::shared_ptr<detail::MediaWorker> worker;
#endif
  void Schedule(unsigned delay = 0) {
#ifdef __EMSCRIPTEN__
    auto self = shared_from_this();
    detail::DispatchMedia([self] { self->Run(); }, delay);
#else
    worker->Schedule(delay);
#endif
  }

  void Run() {
    auto result = CodecResult<void>::Success();
    try {
      if (!backend) {
        const auto valid = detail::ValidateConfig(config);
        if (!valid.Succeeded()) result = CodecResult<void>::Failure(valid.Error());
        else if (auto prepared = detail::PrepareDecoder(config); !prepared.Succeeded() || !prepared.Value()) {
          result = CodecResult<void>::Failure(prepared.Succeeded() ?
              detail::Error(CodecErrorCode::Unsupported, "A platform probe requires complete video parameter sets") : prepared.Error());
        } else {
          const auto* audio = std::get_if<AudioDecoderConfig>(&config);
          backend = audio ? AudioBackend(*audio)() : VideoBackend(std::get<VideoDecoderConfig>(config))();
          result = backend->Open(config);
        }
      }
      if (result.Succeeded()) {
        const auto ready = backend->Ready();
        if (!ready.Succeeded()) result = CodecResult<void>::Failure(ready.Error());
        else if (!ready.Value()) {
          Schedule(2);
          return;
        }
      }
    } catch (const std::exception& error) {
      result = CodecResult<void>::Failure(detail::Error(CodecErrorCode::PlatformFailure, error.what()));
    }
    if (backend) {
      auto closed = backend->Close();
      backend.reset();
      if (!closed.Succeeded()) result = std::move(closed);
    }
#ifdef __EMSCRIPTEN__
    if (completion) completion(std::move(result));
#else
    worker->Finish(std::move(result), std::move(completion));
#endif
  }
};
template<class Config> void ProbeConfig(const Config& config, std::function<void(CodecResult<void>)> completion) {
  auto probe = std::make_shared<ProbeState>();
  auto copy = config;
  copy.wakeup = {};
  copy.cleanup_completed = {};
  probe->config = std::move(copy);
  probe->completion = std::move(completion);
#ifndef __EMSCRIPTEN__
  probe->worker = detail::MediaWorker::Start([probe](bool) { probe->Run(); });
#endif
  probe->Schedule();
}

template<class T> CodecResult<T> Closed() {
  return CodecResult<T>::Failure(detail::Error(CodecErrorCode::Closed, "Decoder handle has no session"));
}
} // namespace

AudioDecoder::AudioDecoder(std::shared_ptr<detail::DecoderState<AudioDecodeOutput>> state) : state_(std::move(state)) {}
AudioDecoder::AudioDecoder(AudioDecoder&&) noexcept = default;

AudioDecoder& AudioDecoder::operator=(AudioDecoder&& other) noexcept {
  if (this != &other) { Close(); state_ = std::move(other.state_); }
  return *this;
}

AudioDecoder::~AudioDecoder() { Close(); }

CodecResult<AudioDecoder> AudioDecoder::Create(const AudioDecoderConfig& config) {
  auto state = detail::DecoderState<AudioDecodeOutput>::Create(PlatformAudioConfig(config), AudioBackend(config));
  if (!state.Succeeded()) return CodecResult<AudioDecoder>::Failure(state.Error());
  return CodecResult<AudioDecoder>::Success(AudioDecoder(std::move(state).Value()));
}

void AudioDecoder::Probe(const AudioDecoderConfig& config, std::function<void(CodecResult<void>)> completion) {
  ProbeConfig(PlatformAudioConfig(config), std::move(completion));
}

CodecResult<SubmitStatus> AudioDecoder::TrySubmit(const EncodedPacket& packet) { return state_ ? state_->Submit(packet) : Closed<SubmitStatus>(); }

CodecResult<std::optional<AudioDecodeOutput>> AudioDecoder::TryRead() { return state_ ? state_->Read() : Closed<std::optional<AudioDecodeOutput>>(); }

CodecResult<void> AudioDecoder::Finish() { return state_ ? state_->Finish() : Closed<void>(); }

CodecResult<void> AudioDecoder::Reset() { return state_ ? state_->Reset() : Closed<void>(); }

void AudioDecoder::Close() noexcept { if (state_) state_->Close(); }

VideoDecoder::VideoDecoder(std::shared_ptr<detail::DecoderState<VideoDecodeOutput>> state) : state_(std::move(state)) {}
VideoDecoder::VideoDecoder(VideoDecoder&&) noexcept = default;

VideoDecoder& VideoDecoder::operator=(VideoDecoder&& other) noexcept {
  if (this != &other) { Close(); state_ = std::move(other.state_); }
  return *this;
}

VideoDecoder::~VideoDecoder() { Close(); }

CodecResult<VideoDecoder> VideoDecoder::Create(const VideoDecoderConfig& config) {
  return detail::VideoDecoderAccess::Create(config, VideoBackend(config));
}

CodecResult<VideoDecoder> detail::VideoDecoderAccess::Create(const VideoDecoderConfig& config, BackendFactory factory) {
  auto state = DecoderState<VideoDecodeOutput>::Create(config, std::move(factory));
  if (!state.Succeeded()) return CodecResult<VideoDecoder>::Failure(state.Error());
  return CodecResult<VideoDecoder>::Success(VideoDecoder(std::move(state).Value()));
}

void VideoDecoder::Probe(const VideoDecoderConfig& config, std::function<void(CodecResult<void>)> completion) {
  ProbeConfig(config, std::move(completion));
}

CodecResult<SubmitStatus> VideoDecoder::TrySubmit(const EncodedPacket& packet) { return state_ ? state_->Submit(packet) : Closed<SubmitStatus>(); }

CodecResult<std::optional<VideoDecodeOutput>> VideoDecoder::TryRead() { return state_ ? state_->Read() : Closed<std::optional<VideoDecodeOutput>>(); }

CodecResult<void> VideoDecoder::Finish() { return state_ ? state_->Finish() : Closed<void>(); }

CodecResult<void> VideoDecoder::Reset() { return state_ ? state_->Reset() : Closed<void>(); }

void VideoDecoder::Close() noexcept { if (state_) state_->Close(); }
} // namespace huxerui::media
