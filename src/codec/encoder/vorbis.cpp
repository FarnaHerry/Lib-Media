#ifdef MEDIA_HAS_VORBIS_ENCODER

#include "backend.h"
#include "../vorbis.h"

#include <vorbis/vorbisenc.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace huxerui::media::detail {
namespace {
class VorbisEncoder final : public AudioEncoderBackend {
public:
  ~VorbisEncoder() override { Release(); }

  CodecResult<void> Open(const AudioEncoderConfig& config) override {
    using R = CodecResult<void>;
    input_ = config.input;
    vorbis_info_init(&info_);
    vorbis_comment_init(&comments_);
    initialized_ = true;
    if (vorbis_encode_setup_managed(&info_, input_.ChannelCount(), input_.sample_rate, -1, config.bitrate, -1) ||
        vorbis_encode_ctl(&info_, OV_ECTL_RATEMANAGE2_SET, nullptr) || vorbis_encode_setup_init(&info_))
      return R::Failure(Error(CodecErrorCode::Unsupported, "Vorbis rejected the nominal bitrate, sample rate or channels"));
    if (vorbis_analysis_init(&dsp_, &info_) || vorbis_block_init(&dsp_, &block_))
      return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot initialize Vorbis analysis"));
    std::array<ogg_packet, 3> packets{};
    if (vorbis_analysis_headerout(&dsp_, &comments_, &packets[0], &packets[1], &packets[2]))
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "Cannot create Vorbis headers"));
    std::array<Bytes, 3> headers;
    for (unsigned i = 0; i < headers.size(); ++i) {
      const auto bytes = std::as_bytes(std::span(packets[i].packet, packets[i].bytes));
      headers[i].assign(bytes.begin(), bytes.end());
    }
    try {
      format_ = AudioEncodeFormat{input_.sample_rate, input_.channel_layout, PackVorbisHeaders(headers), CodecId::Vorbis};
    } catch (const ContainerError& error) {
      return R::Failure(Error(CodecErrorCode::ResourceExhausted, error.message));
    }
    return R::Success();
  }

  CodecResult<SubmitStatus> Submit(std::span<const std::byte> pcm, std::uint32_t samples, std::int64_t) override {
    using R = CodecResult<SubmitStatus>;
    auto** planes = vorbis_analysis_buffer(&dsp_, samples);
    if (!planes) return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Cannot allocate Vorbis input"));
    const auto channels = input_.ChannelCount();
    for (unsigned c = 0; c < channels; ++c) {
      auto* plane = planes[WaveToVorbisChannel(c, channels)];
      for (unsigned i = 0; i < samples; ++i) {
        const auto index = i * channels + c;
        if (input_.sample_format == AudioSampleFormat::S16) {
          std::int16_t value;
          std::memcpy(&value, pcm.data() + index * 2, 2);
          plane[i] = value / 32768.0f;
        } else {
          float value;
          std::memcpy(&value, pcm.data() + index * 4, 4);
          if (!std::isfinite(value)) return R::Failure(Error(CodecErrorCode::InvalidData, "Non-finite Vorbis input"));
          plane[i] = std::clamp(value, -1.0f, 1.0f);
        }
      }
    }
    if (vorbis_analysis_wrote(&dsp_, samples))
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "Vorbis input failed"));
    return R::Success(SubmitStatus::Accepted);
  }

  CodecResult<std::optional<AudioEncoderBackendOutput>> Poll() override {
    using R = CodecResult<std::optional<AudioEncoderBackendOutput>>;
    if (format_) {
      auto format = std::move(*format_);
      format_.reset();
      return R::Success(std::move(format));
    }
    const auto available = vorbis_analysis_blockout(&dsp_, &block_);
    if (!available) {
      if (finished_) return R::Success(AudioEncoderEnd{0, std::nullopt});
      return R::Success(std::nullopt);
    }
    ogg_packet packet{};
    if (available < 0 || vorbis_analysis(&block_, &packet) || packet.bytes <= 0 || packet.bytes > kAudioEncoderPacketBytes)
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "Vorbis packet analysis failed"));
    const auto block = vorbis_packet_blocksize(&info_, &packet);
    if (block <= 0) return R::Failure(Error(CodecErrorCode::InvalidData, "Invalid Vorbis analysis block"));
    const auto count = VorbisOverlap(previous_, block);
    previous_ = block;
    if (position_ > INT64_MAX - count)
      return R::Failure(Error(CodecErrorCode::InvalidData, "Vorbis timeline overflow"));
    const auto bytes = std::as_bytes(std::span(packet.packet, packet.bytes));
    EncodedPacket result{Own(Bytes(bytes.begin(), bytes.end())), {position_, input_.sample_rate}, {},
        MediaTimestamp{count, input_.sample_rate}, true};
    position_ += count;
    return R::Success(std::move(result));
  }

  CodecResult<SubmitStatus> Finish() override {
    if (vorbis_analysis_wrote(&dsp_, 0))
      return CodecResult<SubmitStatus>::Failure(Error(CodecErrorCode::PlatformFailure, "Vorbis drain failed"));
    finished_ = true;
    return CodecResult<SubmitStatus>::Success(SubmitStatus::Accepted);
  }

  CodecResult<void> Close() override {
    Release();
    return CodecResult<void>::Success();
  }

private:
  void Release() {
    if (!std::exchange(initialized_, false)) return;
    vorbis_block_clear(&block_);
    vorbis_dsp_clear(&dsp_);
    vorbis_comment_clear(&comments_);
    vorbis_info_clear(&info_);
  }

  AudioFormat input_;
  std::optional<AudioEncodeFormat> format_;
  vorbis_info info_{};
  vorbis_comment comments_{};
  vorbis_dsp_state dsp_{};
  vorbis_block block_{};
  unsigned previous_ = 0;
  std::int64_t position_ = 0;
  bool initialized_ = false, finished_ = false;
};
}

std::unique_ptr<AudioEncoderBackend> MakeVorbisEncoderBackend() {
  return std::make_unique<VorbisEncoder>();
}
} // namespace huxerui::media::detail
#endif
