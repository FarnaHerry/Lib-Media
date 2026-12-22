#ifdef MEDIA_HAS_VPX

#include "backend.h"

#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

#include <cstring>
#include <utility>

namespace huxerui::media::detail {
namespace {
class VpxDecoder final : public DecoderBackend {
public:
  ~VpxDecoder() override {
    if (opened_) vpx_codec_destroy(&codec_);
  }

  CodecResult<void> Open(const DecoderConfig& config) override {
    const auto& video = std::get<VideoDecoderConfig>(config);
    settings_ = {2, video.width, video.height};
    layout_ = video.output;
    auto* decoder = video.codec == CodecId::Vp8 ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx();
    if (vpx_codec_dec_init(&codec_, decoder, &settings_, 0))
      return CodecResult<void>::Failure(Error(CodecErrorCode::Unsupported, "Cannot open libvpx decoder", vpx_codec_error(&codec_)));
    opened_ = true;
    return CodecResult<void>::Success();
  }

  CodecResult<SubmitStatus> Submit(const EncodedPacket& packet) override {
    using R = CodecResult<SubmitStatus>;
    if (output_) return R::Success(SubmitStatus::WouldBlock);
    const auto data = packet.data.AsBytes();
    if (data.size() > UINT_MAX || vpx_codec_decode(&codec_, reinterpret_cast<const unsigned char*>(data.data()),
        static_cast<unsigned>(data.size()), nullptr, 0))
      return R::Failure(Error(CodecErrorCode::InvalidData, "libvpx decoding failed", vpx_codec_error(&codec_)));
    vpx_codec_iter_t cursor = nullptr;
    if (const auto* image = vpx_codec_get_frame(&codec_, &cursor)) {
      if (image->fmt != VPX_IMG_FMT_I420 || !image->d_w || !image->d_h ||
          image->d_w > settings_.w || image->d_h > settings_.h)
        return R::Failure(Error(CodecErrorCode::Unsupported, "Unexpected libvpx image format or dimensions"));
      output_ = DecodedFrame{CopyPixels(*image, packet)};
      if (vpx_codec_get_frame(&codec_, &cursor))
        return R::Failure(Error(CodecErrorCode::InvalidData, "Multiple visible pictures in one VP8/VP9 packet"));
    }
    return R::Success(SubmitStatus::Accepted);
  }

  CodecResult<std::optional<BackendOutput>> Poll() override {
    return CodecResult<std::optional<BackendOutput>>::Success(std::exchange(output_, std::nullopt));
  }

  CodecResult<SubmitStatus> Finish() override {
    if (output_) return CodecResult<SubmitStatus>::Success(SubmitStatus::WouldBlock);
    output_ = EndOfStream{};
    return CodecResult<SubmitStatus>::Success(SubmitStatus::Accepted);
  }

  CodecResult<void> Close() override {
    output_.reset();
    if (std::exchange(opened_, false) && vpx_codec_destroy(&codec_))
      return CodecResult<void>::Failure(Error(CodecErrorCode::PlatformFailure, "Cannot close libvpx decoder"));
    return CodecResult<void>::Success();
  }

private:
  VideoFrame CopyPixels(const vpx_image_t& image, const EncodedPacket& packet) const {
    VideoFormat format{.width = image.d_w, .height = image.d_h, .visible = {0, 0, image.d_w, image.d_h},
        .pixel_format = layout_};
    format.range = image.range == VPX_CR_FULL_RANGE ? ColorRange::Full : ColorRange::Limited;
    if (image.cs == VPX_CS_BT_709) format.matrix = ColorMatrix::BT709;
    if (image.cs == VPX_CS_BT_601) format.matrix = ColorMatrix::BT601;
    VideoFrame frame{format, packet.pts, packet.duration, {}};
    const bool planar = layout_ == VideoPixelFormat::I420;
    for (unsigned i = 0; i < (planar ? 3u : 2u); ++i) {
      const auto width = i ? (image.d_w + 1) / 2 : image.d_w;
      const auto rows = i ? (image.d_h + 1) / 2 : image.d_h;
      const auto pixel = i && !planar ? 2u : 1u;
      const auto stride = std::size_t(width) * pixel;
      Bytes bytes(stride * rows);
      for (std::size_t y = 0; y < rows; ++y) {
        const auto* source = image.planes[i] + y * image.stride[i];
        auto* target = bytes.data() + y * stride;
        if (pixel == 1) std::memcpy(target, source, width);
        else {
          const auto* v = image.planes[2] + y * image.stride[2];
          for (unsigned x = 0; x < width; ++x) {
            target[2 * x] = std::byte(source[x]);
            target[2 * x + 1] = std::byte(v[x]);
          }
        }
      }
      frame.planes.push_back({Own(std::move(bytes)), stride, pixel});
    }
    return frame;
  }

  vpx_codec_ctx_t codec_{};
  vpx_codec_dec_cfg_t settings_{};
  VideoPixelFormat layout_{};
  std::optional<BackendOutput> output_;
  bool opened_ = false;
};
}

std::unique_ptr<DecoderBackend> MakeVpxDecoderBackend() {
  return std::make_unique<VpxDecoder>();
}
} // namespace huxerui::media::detail
#endif
