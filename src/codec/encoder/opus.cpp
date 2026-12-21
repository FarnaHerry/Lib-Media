#ifdef MEDIA_HAS_OPUS

#include "backend.h"

#include <opus/opus.h>

#include <array>
#include <cstring>
#include <utility>

namespace huxerui::media::detail {
namespace {
class OpusAudioEncoder final : public AudioEncoderBackend {
public:
  CodecResult<void> Open(const AudioEncoderConfig& config) override {
    using R = CodecResult<void>;
    int status = OPUS_OK;
    encoder_.reset(opus_encoder_create(48000, config.input.ChannelCount(), OPUS_APPLICATION_AUDIO, &status));
    if (!encoder_) return R::Failure(Error(CodecErrorCode::PlatformFailure, "Cannot open libopus", opus_strerror(status)));
    if (opus_encoder_ctl(encoder_.get(), OPUS_SET_BITRATE(config.bitrate)) != OPUS_OK ||
        opus_encoder_ctl(encoder_.get(), OPUS_GET_LOOKAHEAD(&delay_)) != OPUS_OK || delay_ < 0 || delay_ >= Block)
      return R::Failure(Error(CodecErrorCode::Unsupported, "Invalid Opus encoder bitrate or lookahead"));
    output_ = DescribeOpus(config, std::uint16_t(delay_));
    return R::Success();
  }

  CodecResult<SubmitStatus> Submit(std::span<const std::byte> pcm, std::uint32_t, std::int64_t) override {
    std::memcpy(samples_.data(), pcm.data(), pcm.size());
    return Encode();
  }

  CodecResult<std::optional<AudioEncoderBackendOutput>> Poll() override {
    if (finished_ && !output_) {
      output_ = AudioEncoderEnd{};
      finished_ = false;
    }
    return CodecResult<std::optional<AudioEncoderBackendOutput>>::Success(std::exchange(output_, std::nullopt));
  }

  CodecResult<SubmitStatus> Finish() override {
    finished_ = true;
    if (!delay_) return CodecResult<SubmitStatus>::Success(SubmitStatus::Accepted);
    samples_.fill(0);
    return Encode();
  }

  CodecResult<void> Close() override {
    encoder_.reset();
    return CodecResult<void>::Success();
  }

private:
  CodecResult<SubmitStatus> Encode() {
    using R = CodecResult<SubmitStatus>;
    std::array<unsigned char, 4000> bytes;
    const auto size = opus_encode(encoder_.get(), samples_.data(), Block, bytes.data(), bytes.size());
    if (size < 0) return R::Failure(Error(CodecErrorCode::PlatformFailure, "Opus encoding failed", opus_strerror(size)));
    const auto packet = std::as_bytes(std::span(bytes).first(size));
    output_ = EncodedPacket{.data = Own(Bytes(packet.begin(), packet.end()))};
    return R::Success(SubmitStatus::Accepted);
  }

  static constexpr int Block = AudioEncoderBlockSamples(CodecId::Opus);
  std::unique_ptr<::OpusEncoder, decltype(&opus_encoder_destroy)> encoder_{nullptr, opus_encoder_destroy};
  std::array<opus_int16, Block * 2> samples_{};
  std::optional<AudioEncoderBackendOutput> output_;
  opus_int32 delay_ = 0;
  bool finished_ = false;
};
}

std::unique_ptr<AudioEncoderBackend> MakeOpusEncoderBackend() {
  return std::make_unique<OpusAudioEncoder>();
}
} // namespace huxerui::media::detail
#endif
