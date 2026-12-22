#ifdef MEDIA_HAS_VPX

#include "backend.h"

#include <vpx/vp8cx.h>
#include <vpx/vpx_encoder.h>

#include <algorithm>
#include <utility>

namespace huxerui::media::detail {
namespace {
class VpxEncoder final : public VideoEncoderBackend {
public:
  ~VpxEncoder() override {
    if (opened_) vpx_codec_destroy(&codec_);
  }

  CodecResult<void> Open(const VideoEncoderConfig& config) override {
    using R = CodecResult<void>;
    const bool vp9 = config.codec == CodecId::Vp9;
    auto* codec_interface = vp9 ? vpx_codec_vp9_cx() : vpx_codec_vp8_cx();
    vpx_codec_enc_cfg_t settings{};
    if (vpx_codec_enc_config_default(codec_interface, &settings, 0))
      return R::Failure(Error(CodecErrorCode::Unsupported, "Cannot obtain libvpx encoder settings"));
    settings.g_w = config.input.width;
    settings.g_h = config.input.height;
    settings.g_timebase = {1, 1000000};
    settings.g_threads = 2;
    settings.g_lag_in_frames = 0;
    settings.rc_end_usage = config.bitrate_mode == VideoBitrateMode::Constant ? VPX_CBR : VPX_VBR;
    settings.rc_target_bitrate = (config.bitrate + 999) / 1000;
    settings.rc_dropframe_thresh = 0;
    settings.kf_max_dist = config.key_frame_interval;
    if (vpx_codec_enc_init(&codec_, codec_interface, &settings, 0))
      return R::Failure(Error(CodecErrorCode::Unsupported, "Cannot open libvpx", vpx_codec_error(&codec_)));
    opened_ = true;
    const auto color = config.input.matrix == ColorMatrix::BT709 ? VPX_CS_BT_709 :
        config.input.matrix == ColorMatrix::BT601 ? VPX_CS_BT_601 : VPX_CS_UNKNOWN;
    if (vpx_codec_control(&codec_, VP8E_SET_ENABLEAUTOALTREF, 0u) ||
        vpx_codec_control(&codec_, VP8E_SET_CPUUSED, config.realtime ? 7 : 4) ||
        (vp9 && (vpx_codec_control(&codec_, VP9E_SET_COLOR_SPACE, int(color)) ||
                 vpx_codec_control(&codec_, VP9E_SET_COLOR_RANGE, int(config.input.range == ColorRange::Full)))))
      return R::Failure(Error(CodecErrorCode::Unsupported, "libvpx encoder rejected its controls", vpx_codec_error(&codec_)));
    pixels_.resize(std::size_t(settings.g_w) * settings.g_h * 3 / 2);
    if (!vpx_img_wrap(&image_, VPX_IMG_FMT_I420, settings.g_w, settings.g_h, 1, reinterpret_cast<unsigned char*>(pixels_.data())))
      return R::Failure(Error(CodecErrorCode::Unsupported, "Cannot wrap libvpx input pixels"));
    max_bytes_ = config.max_packet_bytes;
    deadline_ = config.realtime ? VPX_DL_REALTIME : VPX_DL_GOOD_QUALITY;
    duration_ = std::max<std::uint64_t>(1, 1000000ull * config.frame_rate_denominator / config.frame_rate_numerator);
    output_ = VideoEncodeFormat{settings.g_w, settings.g_h, config.input.visible, {}, config.codec};
    return R::Success();
  }

  CodecResult<SubmitStatus> Submit(const VideoFrame& frame) override {
    using R = CodecResult<SubmitStatus>;
    CopyVideoEncoderPixels(frame, VideoPixelFormat::I420, pixels_);
    const auto duration = frame.duration ? frame.duration->Rescale(1000000) : std::nullopt;
    const auto ticks = duration && duration->ticks > 0 ? duration->ticks : duration_;
    const auto flags = std::exchange(key_, false) ? VPX_EFLAG_FORCE_KF : 0;
    if (vpx_codec_encode(&codec_, &image_, frame.pts.ticks, ticks, flags, deadline_))
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "libvpx encoding failed", vpx_codec_error(&codec_)));
    vpx_codec_iter_t cursor = nullptr;
    while (const auto* output = vpx_codec_get_cx_data(&codec_, &cursor)) {
      if (output->kind != VPX_CODEC_CX_FRAME_PKT) continue;
      const auto& packet = output->data.frame;
      if (output_ || packet.sz > max_bytes_)
        return R::Failure(Error(CodecErrorCode::ResourceExhausted, "libvpx output exceeds the reserved packet window"));
      const auto* bytes = static_cast<const std::byte*>(packet.buf);
      output_ = EncodedPacket{Own(Bytes(bytes, bytes + packet.sz)), {packet.pts, 1000000}};
    }
    if (!output_) return R::Failure(Error(CodecErrorCode::InvalidData, "libvpx encoder delayed a zero-lag picture"));
    return R::Success(SubmitStatus::Accepted);
  }

  CodecResult<std::optional<VideoEncoderBackendOutput>> Poll() override {
    return CodecResult<std::optional<VideoEncoderBackendOutput>>::Success(std::exchange(output_, std::nullopt));
  }

  CodecResult<void> RequestKeyFrame() override {
    key_ = true;
    return CodecResult<void>::Success();
  }

  CodecResult<SubmitStatus> Finish() override {
    using R = CodecResult<SubmitStatus>;
    if (vpx_codec_encode(&codec_, nullptr, 0, 0, 0, deadline_))
      return R::Failure(Error(CodecErrorCode::PlatformFailure, "libvpx drain failed", vpx_codec_error(&codec_)));
    vpx_codec_iter_t cursor = nullptr;
    while (const auto* output = vpx_codec_get_cx_data(&codec_, &cursor))
      if (output->kind == VPX_CODEC_CX_FRAME_PKT)
        return R::Failure(Error(CodecErrorCode::InvalidData, "Unexpected delayed libvpx frame"));
    output_ = VideoEncoderEnd{};
    return R::Success(SubmitStatus::Accepted);
  }

  CodecResult<void> Close() override {
    if (std::exchange(opened_, false) && vpx_codec_destroy(&codec_))
      return CodecResult<void>::Failure(Error(CodecErrorCode::PlatformFailure, "Cannot close libvpx"));
    return CodecResult<void>::Success();
  }

private:
  vpx_codec_ctx_t codec_{};
  vpx_image_t image_{};
  Bytes pixels_;
  std::optional<VideoEncoderBackendOutput> output_;
  std::size_t max_bytes_ = 0;
  unsigned long deadline_ = 0, duration_ = 0;
  bool opened_ = false, key_ = false;
};
}

std::unique_ptr<VideoEncoderBackend> MakeVpxEncoderBackend() {
  return std::make_unique<VpxEncoder>();
}
} // namespace huxerui::media::detail
#endif
