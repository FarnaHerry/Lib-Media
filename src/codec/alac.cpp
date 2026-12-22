#ifdef MEDIA_HAS_ALAC

#include "decoder/backend.h"
#include "decoder/copy.h"
#include "encoder/backend.h"
#include "container/container_io.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#if LIBAVUTIL_VERSION_MAJOR < 57 || LIBAVCODEC_VERSION_MAJOR < 59
#error "The optional ALAC backend requires FFmpeg 5.1 or later"
#endif
}

#include <array>
#include <cstring>
#include <utility>

namespace huxerui::media::detail {
namespace {
class AlacContext {
public:
  ~AlacContext() { Release(); }

  CodecResult<void> Open(const AudioFormat& pcm, ByteView config = {}) {
    using R = CodecResult<void>;
    if (pcm.sample_rate > INT_MAX)
      return R::Failure(Error(CodecErrorCode::Unsupported, "ALAC sample rate exceeds the software codec limit"));
    const bool encode = config.empty();
    const auto* codec = encode ? avcodec_find_encoder(AV_CODEC_ID_ALAC) : avcodec_find_decoder(AV_CODEC_ID_ALAC);
    if (!codec || (codec->capabilities & AV_CODEC_CAP_DELAY))
      return R::Failure(Error(CodecErrorCode::Unsupported, "The selected libavcodec lacks a synchronous ALAC codec"));
    context = avcodec_alloc_context3(codec);
    frame = av_frame_alloc();
    packet = av_packet_alloc();
    if (!context || !frame || !packet)
      return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot allocate ALAC codec state"));
    context->thread_count = 1;
    context->sample_rate = pcm.sample_rate;
    av_channel_layout_from_mask(&context->ch_layout, pcm.SpeakerMask());
    if (encode) {
      context->sample_fmt = AV_SAMPLE_FMT_S16P;
      context->time_base = {1, context->sample_rate};
    } else {
      if (config.size() != 24) return R::Failure(Error(CodecErrorCode::InvalidArgument, "Invalid ALAC configuration"));
      constexpr std::array<unsigned char, 12> atom{0, 0, 0, 36, 'a', 'l', 'a', 'c'};
      context->extradata_size = 36;
      context->extradata = static_cast<std::uint8_t*>(av_mallocz(36 + AV_INPUT_BUFFER_PADDING_SIZE));
      if (!context->extradata) return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot allocate ALAC configuration"));
      std::memcpy(context->extradata, atom.data(), atom.size());
      std::memcpy(context->extradata + atom.size(), config.data(), config.size());
    }
    if (avcodec_open2(context, codec, nullptr) < 0 || context->ch_layout.order != AV_CHANNEL_ORDER_NATIVE ||
        context->ch_layout.u.mask != pcm.SpeakerMask() || context->sample_rate != pcm.sample_rate)
      return R::Failure(Error(CodecErrorCode::Unsupported, "libavcodec rejected the ALAC stream format"));
    return R::Success();
  }

  void Release() {
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&context);
  }

  AVCodecContext* context = nullptr;
  AVFrame* frame = nullptr;
  AVPacket* packet = nullptr;
};

class AlacEncoder final : public AudioEncoderBackend {
public:
  CodecResult<void> Open(const AudioEncoderConfig& config) override {
    using R = CodecResult<void>;
    auto opened = codec_.Open(config.input);
    if (!opened.Succeeded()) return opened;
    const auto& context = *codec_.context;
    if (context.extradata_size != 36 || context.frame_size != AudioEncoderBlockSamples(CodecId::Alac))
      return R::Failure(Error(CodecErrorCode::Unsupported, "Unexpected ALAC frame length or cookie"));
    const auto* cookie = reinterpret_cast<const std::byte*>(context.extradata + 12);
    output_ = AudioEncodeFormat{config.input.sample_rate, config.input.channel_layout, Bytes(cookie, cookie + 24), CodecId::Alac};
    return R::Success();
  }

  CodecResult<SubmitStatus> Submit(ByteView pcm, std::uint32_t samples, std::int64_t first) override {
    using R = CodecResult<SubmitStatus>;
    auto* frame = codec_.frame;
    const auto& context = *codec_.context;
    av_frame_unref(frame);
    frame->nb_samples = samples;
    frame->pts = first;
    frame->format = context.sample_fmt;
    frame->sample_rate = context.sample_rate;
    if (av_channel_layout_copy(&frame->ch_layout, &context.ch_layout) < 0 || av_frame_get_buffer(frame, 0) < 0)
      return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot allocate ALAC PCM input"));
    const auto channels = context.ch_layout.nb_channels;
    for (int c = 0; c < channels; ++c)
      for (unsigned i = 0; i < samples; ++i)
        std::memcpy(frame->data[c] + i * 2, pcm.data() + (i * channels + c) * 2, 2);
    auto* packet = codec_.packet;
    if (avcodec_send_frame(codec_.context, frame) < 0 || avcodec_receive_packet(codec_.context, packet) < 0 ||
        packet->size <= 0 || packet->size > kAudioEncoderPacketBytes)
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "ALAC encoding failed"));
    const auto* bytes = reinterpret_cast<const std::byte*>(packet->data);
    const auto rate = static_cast<unsigned>(context.sample_rate);
    output_ = EncodedPacket{Own(Bytes(bytes, bytes + packet->size)), {first, rate}, {}, MediaTimestamp{samples, rate}, true};
    av_packet_unref(packet);
    return R::Success(SubmitStatus::Accepted);
  }

  CodecResult<std::optional<AudioEncoderBackendOutput>> Poll() override {
    return CodecResult<std::optional<AudioEncoderBackendOutput>>::Success(std::exchange(output_, std::nullopt));
  }

  CodecResult<SubmitStatus> Finish() override {
    output_ = AudioEncoderEnd{0, 0};
    return CodecResult<SubmitStatus>::Success(SubmitStatus::Accepted);
  }

  CodecResult<void> Close() override {
    codec_.Release();
    return CodecResult<void>::Success();
  }

private:
  AlacContext codec_;
  std::optional<AudioEncoderBackendOutput> output_;
};

class AlacDecoder final : public DecoderBackend {
public:
  CodecResult<void> Open(const DecoderConfig& config) override {
    const auto& audio = std::get<AudioDecoderConfig>(config);
    pcm_ = audio.output;
    config_ = ParseAlac(audio.initialization_data, ContainerErrorCode::InvalidArgument);
    return codec_.Open(pcm_, audio.initialization_data);
  }

  CodecResult<SubmitStatus> Submit(const EncodedPacket& input) override {
    using R = CodecResult<SubmitStatus>;
    if (output_) return R::Success(SubmitStatus::WouldBlock);
    auto* packet = codec_.packet;
    const auto bytes = input.data.AsBytes();
    if (bytes.size() > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE || av_new_packet(packet, static_cast<int>(bytes.size())) < 0)
      return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot allocate ALAC packet"));
    std::memcpy(packet->data, bytes.data(), bytes.size());
    const auto status = avcodec_send_packet(codec_.context, packet);
    av_packet_unref(packet);
    auto* frame = codec_.frame;
    if (status < 0 || avcodec_receive_frame(codec_.context, frame) < 0 || frame->nb_samples <= 0 ||
        frame->ch_layout.nb_channels != pcm_.ChannelCount() || (frame->format != AV_SAMPLE_FMT_S16P && frame->format != AV_SAMPLE_FMT_S32P))
      return R::Failure(Error(CodecErrorCode::InvalidData, "Invalid ALAC packet or PCM output"));
    try {
      if (frame->nb_samples != AlacPacketSamples(bytes, config_, ContainerErrorCode::InvalidData))
        return R::Failure(Error(CodecErrorCode::InvalidData, "ALAC output length differs from the packet"));
    } catch (const ContainerError& error) {
      return R::Failure(Error(CodecErrorCode::InvalidData, error.message));
    }
    auto format = pcm_;
    format.packing = AudioPacking::Planar;
    format.sample_format = frame->format == AV_SAMPLE_FMT_S16P ? AudioSampleFormat::S16 : AudioSampleFormat::F32;
    AudioFrame audio{format, input.pts, static_cast<unsigned>(frame->nb_samples), {}};
    for (unsigned c = 0; c < format.ChannelCount(); ++c) {
      Bytes plane(std::size_t(audio.sample_count) * format.BytesPerSample());
      if (format.sample_format == AudioSampleFormat::S16) std::memcpy(plane.data(), frame->data[c], plane.size());
      else {
        for (unsigned i = 0; i < audio.sample_count; ++i) {
          std::int32_t sample;
          std::memcpy(&sample, frame->data[c] + i * 4, 4);
          const float value = sample / 2147483648.0f;
          std::memcpy(plane.data() + i * 4, &value, 4);
        }
      }
      audio.planes.push_back(Own(std::move(plane)));
    }
    av_frame_unref(frame);
    auto converted = format == pcm_ ? CodecResult<AudioFrame>::Success(std::move(audio)) : CopyAudio(audio, pcm_);
    if (!converted.Succeeded()) return R::Failure(converted.Error());
    output_ = DecodedFrame{std::move(converted).Value()};
    return R::Success(SubmitStatus::Accepted);
  }

  std::uint32_t PresentationTimescale() const noexcept override { return pcm_.sample_rate; }

  CodecResult<std::optional<BackendOutput>> Poll() override {
    return CodecResult<std::optional<BackendOutput>>::Success(std::exchange(output_, std::nullopt));
  }

  CodecResult<SubmitStatus> Finish() override {
    if (output_) return CodecResult<SubmitStatus>::Success(SubmitStatus::WouldBlock);
    output_ = EndOfStream{};
    return CodecResult<SubmitStatus>::Success(SubmitStatus::Accepted);
  }

  CodecResult<void> Close() override {
    codec_.Release();
    return CodecResult<void>::Success();
  }

private:
  AlacContext codec_;
  AlacConfig config_{};
  AudioFormat pcm_;
  std::optional<BackendOutput> output_;
};
}

std::unique_ptr<AudioEncoderBackend> MakeAlacEncoderBackend() {
#ifdef __APPLE__
  if (!avcodec_find_encoder(AV_CODEC_ID_ALAC)) return MakeAudioEncoderBackend();
#endif
  return std::make_unique<AlacEncoder>();
}

std::unique_ptr<DecoderBackend> MakeAlacDecoderBackend() {
#ifdef __APPLE__
  if (!avcodec_find_decoder(AV_CODEC_ID_ALAC)) return MakeDecoderBackend();
#endif
  return std::make_unique<AlacDecoder>();
}
} // namespace huxerui::media::detail
#endif
