#include "format.h"
#include "../hevc.h"
#include "../nal.h"
#include "../av1.h"
#include "../vorbis.h"
#include "container/container_io.h"
#include "format/platform_video_storage.h"

#ifdef MEDIA_HAS_FLAC_ENCODER
#include <FLAC/format.h>
#endif

#include <algorithm>
#include <bit>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <stdexcept>

namespace huxerui::media::detail {
CodecResult<void> ValidateAudioEncoderConfig(const AudioEncoderConfig& config) {
  using R = CodecResult<void>;
  const auto channels = config.input.ChannelCount();
  const auto sample_bytes = config.input.BytesPerSample();
  const auto rate = config.input.sample_rate;
  const auto& limits = config.limits;
  if (!channels || !sample_bytes || !rate || !limits.input_items || limits.input_bytes < channels * sample_bytes || limits.output_items < 16 ||
      limits.output_bytes < 16 * kAudioEncoderPacketBytes)
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Invalid audio encoder configuration or queue limits"));
  const bool interleaved = config.input.packing == AudioPacking::Interleaved;
  if (config.codec == CodecId::Opus) {
#if defined(_WIN32) && !defined(MEDIA_HAS_OPUS)
    return R::Failure(Error(CodecErrorCode::Unsupported, "Opus encoding requires libopus on Windows"));
#endif
#ifndef MEDIA_HAS_OPUS
    if (channels > 2) return R::Failure(Error(CodecErrorCode::Unsupported, "Multichannel Opus encoding requires libopus"));
#endif
    if (!interleaved || config.input.sample_format != AudioSampleFormat::S16 ||
        config.input.SpeakerMask() != VorbisSpeakerMask(channels) || rate != 48000 ||
        config.bitrate < 6000 || config.bitrate > 510000)
      return R::Failure(Error(CodecErrorCode::Unsupported, "Opus requires interleaved 48 kHz S16 with a supported layout and 6–510 kbps"));
    return R::Success();
  }
  if (config.codec == CodecId::Vorbis) {
#ifdef MEDIA_HAS_VORBIS_ENCODER
    if (!interleaved || rate < 8000 || rate > 192000 || config.input.SpeakerMask() != VorbisSpeakerMask(channels) ||
        !config.bitrate || config.bitrate > INT32_MAX)
      return R::Failure(Error(CodecErrorCode::Unsupported, "Vorbis requires interleaved PCM, a supported layout and a target bitrate"));
    return R::Success();
#else
    return R::Failure(Error(CodecErrorCode::Unsupported, "Vorbis encoding requires libvorbisenc"));
#endif
  }
  if (config.codec == CodecId::Alac) {
#if defined(__APPLE__) || defined(MEDIA_HAS_ALAC)
    if (!interleaved || config.input.sample_format != AudioSampleFormat::S16 || rate < 8000 || rate > 192000 ||
        (channels > 2 && config.input.channel_layout != AudioChannelLayout::Surround51Back))
      return R::Failure(Error(CodecErrorCode::Unsupported, "ALAC requires interleaved S16 mono, stereo or 5.1 back at 8–192 kHz"));
    return R::Success();
#else
    return R::Failure(Error(CodecErrorCode::Unsupported, "ALAC encoding requires AudioConverter or the software ALAC backend"));
#endif
  }
  if (config.codec == CodecId::Flac) {
#ifdef MEDIA_HAS_FLAC_ENCODER
    if (!interleaved || rate < 8000 || rate > 192000)
      return R::Failure(Error(CodecErrorCode::Unsupported, "FLAC encoding requires interleaved S16 or F32 PCM at 8–192 kHz"));
    if (!FLAC__format_sample_rate_is_subset(rate))
      return R::Failure(Error(CodecErrorCode::Unsupported, "FLAC Streamable Subset requires rates above 65535 Hz to be multiples of 10 Hz"));
    return R::Success();
#else
    return R::Failure(Error(CodecErrorCode::Unsupported, "FLAC encoding requires libFLAC"));
#endif
  }
  if (config.codec == CodecId::Mp3) {
#ifndef MEDIA_HAS_MP3_ENCODER
    return R::Failure(Error(CodecErrorCode::Unsupported, "MP3 encoding requires libmp3lame"));
#endif
    constexpr std::uint32_t bitrates[]{32000, 40000, 48000, 56000, 64000, 80000, 96000, 112000,
        128000, 160000, 192000, 224000, 256000, 320000};
    if (std::ranges::find(bitrates, config.bitrate) == std::end(bitrates) || !interleaved ||
        config.input.sample_format != AudioSampleFormat::S16 || channels > 2 ||
        (rate != 32000 && rate != 44100 && rate != 48000))
      return R::Failure(Error(CodecErrorCode::Unsupported, "MP3 encoding requires MPEG-1 Layer III CBR and interleaved S16 mono/stereo at 32, 44.1, or 48 kHz"));
    return R::Success();
  }
  if (config.codec != CodecId::Aac || !config.bitrate || config.bitrate > std::numeric_limits<std::int32_t>::max())
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Invalid audio encoder codec or bitrate"));
  if (channels > 2 || config.input.sample_format != AudioSampleFormat::S16 || !interleaved ||
      (rate != 44100 && rate != 48000))
    return R::Failure(Error(CodecErrorCode::Unsupported, "AAC encoding requires interleaved S16 mono/stereo at 44100 or 48000 Hz"));
  return R::Success();
}

AudioEncodeFormat DescribeOpus(const AudioEncoderConfig& config, std::uint16_t pre_skip) {
  const std::array<std::uint8_t, 19> head{'O','p','u','s','H','e','a','d',1,
      std::uint8_t(config.input.ChannelCount()), std::uint8_t(pre_skip), std::uint8_t(pre_skip >> 8), 0x80, 0xbb};
  const auto bytes = std::as_bytes(std::span(head));
  return {48000, config.input.channel_layout, Bytes(bytes.begin(), bytes.end()), CodecId::Opus};
}

AudioEncodeFormat DescribeAac(const AudioEncoderConfig& config) {
  const auto index = config.input.sample_rate == 48000 ? 3u : 4u;
  const auto asc = (2u << 11) | (index << 7) | (config.input.ChannelCount() << 3);
  return {config.input.sample_rate, config.input.channel_layout, {std::byte(asc >> 8), std::byte(asc & 255)}};
}

CodecResult<void> ValidateAudioEncodeFormat(const AudioEncodeFormat& format, const AudioEncoderConfig& config) {
  using R = CodecResult<void>;
  if (format.codec == config.codec && format.sample_rate == config.input.sample_rate &&
      format.channel_layout == config.input.channel_layout) {
    if (config.codec == CodecId::Opus) {
      try {
        const auto head = ParseOpus(format.initialization_data, ContainerErrorCode::InvalidData);
        if (head.family == unsigned(head.channels > 2) && head.channels == config.input.ChannelCount() &&
            head.pre_skip < AudioEncoderBlockSamples(config.codec))
          return R::Success();
      } catch (const ContainerError& error) {
        return R::Failure(Error(CodecErrorCode::InvalidData, error.message));
      }
    }
    if (config.codec == CodecId::Vorbis || config.codec == CodecId::Alac) {
      try {
        if (config.codec == CodecId::Vorbis) {
          const VorbisHeaders headers(format.initialization_data, ContainerErrorCode::InvalidData);
          if (headers.Rate() == format.sample_rate && headers.Channels() == config.input.ChannelCount()) return R::Success();
        } else {
          const auto info = ParseAlac(format.initialization_data, ContainerErrorCode::InvalidData);
          if (info.sample_rate == format.sample_rate && info.channels == config.input.ChannelCount() &&
              info.bits == 16 && info.frame_length == AudioEncoderBlockSamples(config.codec)) return R::Success();
        }
      } catch (const ContainerError& error) {
        return R::Failure(Error(CodecErrorCode::InvalidData, error.message));
      }
    }
    if (config.codec == CodecId::Mp3 && format.initialization_data.empty()) return R::Success();
    if (config.codec == CodecId::Flac) {
      try {
        const auto info = ParseFlacStreamInfo(format.initialization_data, ContainerErrorCode::InvalidData);
        if (info.rate == format.sample_rate && info.channels == config.input.ChannelCount() &&
            info.bits == (config.input.sample_format == AudioSampleFormat::F32 ? 24u : 16u) &&
            info.max_block == AudioEncoderBlockSamples(config.codec)) return R::Success();
      } catch (const ContainerError& error) {
        return R::Failure(Error(CodecErrorCode::InvalidData, error.message));
      }
    }
    if (config.codec == CodecId::Aac) {
      auto parsed = ParseAac(format.initialization_data);
      if (parsed.Succeeded() && parsed->sample_rate == format.sample_rate &&
          parsed->channels == config.input.ChannelCount()) return R::Success();
    }
  }
  return R::Failure(Error(CodecErrorCode::Unsupported, "Encoder returned an unexpected audio stream format"));
}

CodecResult<AudioEncodeFormat> ReadAudioEncodeFormat(std::span<const std::byte> description, const AudioEncoderConfig& config) {
  using R = CodecResult<AudioEncodeFormat>;
  if (config.codec == CodecId::Opus) {
    const auto channels = config.input.ChannelCount();
    if (description.size() != (channels <= 2 ? 19u : 21u + channels))
      return R::Failure(Error(CodecErrorCode::InvalidData, "OpusHead size differs from the configured layout"));
    AudioEncodeFormat format{48000, config.input.channel_layout, Bytes(description.begin(), description.end()), CodecId::Opus};
    auto valid = ValidateAudioEncodeFormat(format, config);
    return valid.Succeeded() ? R::Success(std::move(format)) : R::Failure(valid.Error());
  }
  // Some platform encoders append an explicit SBR-absent sync extension to the LC base description.
  if ((description.size() != 2 && description.size() != 5) || (description.size() == 5 &&
      (description[2] != std::byte{0x56} || description[3] != std::byte{0xe5} || description[4] != std::byte{0})))
    return R::Failure(Error(CodecErrorCode::Unsupported, "Unsupported AAC encoder initialization data"));
  AudioEncodeFormat format{config.input.sample_rate, config.input.channel_layout, {description[0], description[1]}};
  auto valid = ValidateAudioEncodeFormat(format, config);
  return valid.Succeeded() ? R::Success(std::move(format)) : R::Failure(valid.Error());
}
namespace {
struct VideoSyntaxFailure { CodecError error; };
void VideoInvalid(const char* text) { throw VideoSyntaxFailure{Error(CodecErrorCode::InvalidData, text)}; }

void VideoUnsupported(const char* text) { throw VideoSyntaxFailure{Error(CodecErrorCode::Unsupported, text)}; }
class VideoBits {
public:
  explicit VideoBits(std::span<const std::byte> nal) {
    unsigned zeros = 0;
    for (std::size_t i = 1; i < nal.size(); ++i) {
      const auto value = std::to_integer<unsigned>(nal[i]);
      if (zeros >= 2 && value == 3) { zeros = 0; continue; }
      bytes_.push_back(static_cast<unsigned char>(value));
      zeros = value == 0 ? zeros + 1 : 0;
    }
  }

  unsigned Read(unsigned count) {
    if (count > 32 || count > bytes_.size() * 8 - position_) VideoInvalid("Truncated H.264 encoder syntax");
    unsigned result = 0;
    for (unsigned i = 0; i < count; ++i, ++position_)
      result = (result << 1) | ((bytes_[position_ / 8] >> (7 - position_ % 8)) & 1);
    return result;
  }

  unsigned Unsigned() {
    unsigned zeros = 0;
    while (!Read(1)) if (++zeros > 30) VideoInvalid("H.264 encoder syntax exceeds integer bounds");
    return ((1u << zeros) - 1) + Read(zeros);
  }

  int Signed() { const auto value = Unsigned(); return value & 1 ? int((value + 1) / 2) : -int(value / 2); }

  std::size_t Position() const { return position_; }

  Bytes ReplaceBits(std::byte header, std::size_t first, std::initializer_list<std::pair<unsigned, unsigned>> fields) {
    if (bytes_.empty() || bytes_.back() == 0) VideoInvalid("Invalid H.264 SPS trailing bits");
    const auto end = bytes_.size() * 8 - std::countr_zero(unsigned(bytes_.back()));
    if (position_ >= end) VideoInvalid("Missing H.264 SPS trailing bits");
    std::vector<unsigned char> rbsp;
    unsigned used = 0;
    auto append = [&](unsigned value, unsigned count) {
      while (count) {
        if (!used) rbsp.push_back(0);
        rbsp.back() |= static_cast<unsigned char>(((value >> --count) & 1u) << (7 - used));
        used = (used + 1) % 8;
      }
    };
    const auto suffix = position_;
    position_ = 0;
    while (position_ < first) append(Read(1), 1);
    for (const auto& [value, count] : fields) append(value, count);
    position_ = suffix;
    while (position_ < end) append(Read(1), 1);

    Bytes nal{header};
    unsigned zeros = 0;
    for (const auto value : rbsp) {
      if (zeros == 2 && value <= 3) { nal.push_back(std::byte{3}); zeros = 0; }
      nal.push_back(std::byte{value});
      zeros = value ? 0 : zeros + 1;
    }
    return nal;
  }
private:
  std::vector<unsigned char> bytes_;
  std::size_t position_ = 0;
};
std::vector<std::span<const std::byte>> VideoNals(std::span<const std::byte> bytes, unsigned length_size,
                                                 CodecId codec = CodecId::H264) {
  std::vector<std::span<const std::byte>> result;
  auto append = [&](std::size_t first, std::size_t size) {
    if (!size || result.size() >= 1024) VideoInvalid("Empty video NAL or too many NAL units");
    if (codec == CodecId::Hevc) {
      const auto nal = bytes.subspan(first, size);
      HevcNalType(nal);
      result.push_back(nal);
      return;
    }
    const auto header = std::to_integer<unsigned>(bytes[first]);
    const auto type = header & 31;
    if ((header & 128) || !type || (type > 12 && type != 14)) VideoInvalid("Unsupported H.264 NAL unit");
    if (type == 14 && (size < 4 || !(std::to_integer<unsigned>(bytes[first + 1]) & 128) ||
        std::to_integer<unsigned>(bytes[first + 2]) != 128 ||
        (std::to_integer<unsigned>(bytes[first + 3]) & 23) != 7))
      VideoUnsupported("H.264 prefix requires unsupported extension-layer decoding");
    result.push_back(bytes.subspan(first, size));
  };
  if (length_size) {
    if (length_size != 1 && length_size != 2 && length_size != 4) VideoInvalid("Invalid video NAL length size");
    for (std::size_t i = 0; i < bytes.size();) {
      if (bytes.size() - i < length_size) VideoInvalid("Truncated video NAL length");
      std::size_t size = 0;
      for (unsigned j = 0; j < length_size; ++j) size = (size << 8) | std::to_integer<unsigned>(bytes[i++]);
      if (size > bytes.size() - i) VideoInvalid("Truncated video NAL payload");
      append(i, size); i += size;
    }
  } else {
    std::size_t first = 0, zeros = 0;
    bool found = false;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
      if (bytes[i] == std::byte{0}) { ++zeros; continue; }
      if (bytes[i] == std::byte{1} && zeros >= 2) {
        if (found) append(first, i - zeros - first);
        else if (i != zeros) VideoInvalid("Bytes precede the first video start code");
        first = i + 1; found = true;
      }
      zeros = 0;
    }
    if (!found) VideoInvalid("Missing video start code");
    append(first, bytes.size() - zeros - first);
  }
  if (result.empty()) VideoInvalid("Empty video encoder data");
  return result;
}

unsigned VideoProfileId(H264Profile profile) {
  switch (profile) {
  case H264Profile::Baseline: return 66;
  case H264Profile::Main: return 77;
  case H264Profile::High: return 100;
  }
  return 0;
}

VideoEncodeFormat VideoGeometry(std::span<const std::byte> sps, const VideoEncoderConfig& config, Bytes* completed = nullptr) {
  if (sps.size() > 65535) VideoInvalid("H.264 SPS exceeds its configuration bound");
  VideoBits bits(sps);
  if (bits.Read(8) != VideoProfileId(config.profile)) VideoUnsupported("H.264 encoder changed the requested profile");
  if (bits.Read(8) & 3) VideoInvalid("Invalid reserved H.264 constraint bits");
  if (!bits.Read(8) || bits.Unsigned() > 31) VideoInvalid("Invalid H.264 encoder SPS header");
  if (config.profile == H264Profile::High) {
    if (bits.Unsigned() != 1 || bits.Unsigned() || bits.Unsigned()) VideoUnsupported("H.264 output must be eight-bit 4:2:0");
    if (bits.Read(1)) VideoUnsupported("H.264 transform bypass is unsupported");
    if (bits.Read(1)) for (unsigned i = 0; i < 8; ++i) if (bits.Read(1)) {
      int last = 8, next = 8;
      for (unsigned j = 0; j < (i < 6 ? 16u : 64u); ++j) {
        if (next) next = ((last + bits.Signed()) % 256 + 256) % 256;
        if (next) last = next;
      }
    }
  }
  if (bits.Unsigned() > 12) VideoInvalid("Invalid H.264 frame-number width");
  const auto order = bits.Unsigned();
  if (order == 0) { if (bits.Unsigned() > 12) VideoInvalid("Invalid H.264 picture-order width"); }
  else if (order == 1) {
    bits.Read(1); bits.Signed(); bits.Signed();
    const auto count = bits.Unsigned();
    if (count > 255) VideoInvalid("Invalid H.264 picture-order cycle");
    for (unsigned i = 0; i < count; ++i) bits.Signed();
  } else if (order != 2) VideoInvalid("Invalid H.264 picture order");
  if (bits.Unsigned() > 16) VideoUnsupported("H.264 reference count exceeds decoder support");
  bits.Read(1); // The gaps-allowed declaration does not imply missing input pictures.
  const auto columns = bits.Unsigned(), rows = bits.Unsigned();
  if (columns >= 512 || rows >= 512 || !bits.Read(1)) VideoUnsupported("H.264 output is interlaced or exceeds coded bounds");
  bits.Read(1);
  VideoEncodeFormat format;
  format.width = (columns + 1) * 16; format.height = (rows + 1) * 16;
  unsigned left = 0, right = 0, top = 0, bottom = 0;
  if (bits.Read(1)) { left = bits.Unsigned(); right = bits.Unsigned(); top = bits.Unsigned(); bottom = bits.Unsigned(); }
  if (left > format.width / 2 || right > format.width / 2 - left ||
      top > format.height / 2 || bottom > format.height / 2 - top) VideoInvalid("Invalid H.264 output crop");
  format.visible = {left * 2, top * 2, format.width - (left + right) * 2, format.height - (top + bottom) * 2};
  if (config.input.width && (format.visible.x || format.visible.y || format.visible.width != config.input.width ||
      format.visible.height != config.input.height)) VideoUnsupported("H.264 encoder changed the visible picture");
  unsigned primaries = 2, transfer = 2, matrix = 2, full = 0, video_format = 5;
  const auto vui = bits.Position();
  auto signal = vui;
  bool has_signal = false;
  const bool has_vui = bits.Read(1);
  if (has_vui) {
    if (bits.Read(1)) {
      const auto aspect = bits.Read(8);
      if (aspect == 255) {
        const auto width = bits.Read(16), height = bits.Read(16);
        if (!width || width != height) VideoUnsupported("H.264 encoder changed the pixel aspect ratio");
      } else if (aspect != 0 && aspect != 1) VideoUnsupported("H.264 encoder changed the pixel aspect ratio");
    }
    if (bits.Read(1)) bits.Read(1);
    signal = bits.Position();
    has_signal = bits.Read(1);
    if (has_signal) {
      video_format = bits.Read(3); full = bits.Read(1);
      if (bits.Read(1)) { primaries = bits.Read(8); transfer = bits.Read(8); matrix = bits.Read(8); }
    }
  }
  const auto& input = config.input;
  const auto expected_primaries = input.primaries == ColorPrimaries::BT709 ? 1u :
      input.primaries == ColorPrimaries::BT601_525 ? 6u : 5u;
  const auto expected_transfer = input.transfer == ColorTransfer::BT709 ? 1u :
      input.transfer == ColorTransfer::SRGB ? 13u : 8u;
  if (completed) {
    const bool add_primaries = primaries == 2 && input.primaries != ColorPrimaries::Unknown;
    const bool add_transfer = transfer == 2 && input.transfer != ColorTransfer::Unknown;
    const bool add_matrix = matrix == 2 && input.matrix != ColorMatrix::Unknown;
    const bool add_range = !has_signal && input.range != ColorRange::Unknown;
    if (add_primaries || add_transfer || add_matrix || add_range) {
      if (add_primaries) primaries = expected_primaries;
      if (add_transfer) transfer = expected_transfer;
      if (add_matrix) matrix = input.matrix == ColorMatrix::BT709 ? 1 : 6;
      if (add_range) full = input.range == ColorRange::Full;
      const bool has_color = primaries != 2 || transfer != 2 || matrix != 2;
      const unsigned color_bits = has_color ? 8 : 0;
      // A new VUI has no aspect, overscan, timing, HRD, or bitstream restriction fields.
      *completed = bits.ReplaceBits(sps.front(), signal, {{4, has_vui ? 0u : 3u}, {1, 1}, {video_format, 3},
          {full, 1}, {has_color, 1}, {primaries, color_bits}, {transfer, color_bits}, {matrix, color_bits},
          {0, has_vui ? 0u : 6u}});
    }
  }
  if ((input.primaries != ColorPrimaries::Unknown && primaries != expected_primaries) ||
      (input.transfer != ColorTransfer::Unknown && transfer != expected_transfer) ||
      (input.matrix == ColorMatrix::BT709 && matrix != 1) ||
      (input.matrix == ColorMatrix::BT601 && matrix != 5 && matrix != 6) ||
      (input.range != ColorRange::Unknown && bool(full) != (input.range == ColorRange::Full)))
    VideoUnsupported("H.264 encoder did not preserve requested color signaling");
  return format;
}

VideoEncodeFormat DescribeHevc(std::span<const std::byte> description, const VideoEncoderConfig& config) {
  const auto nals = description.front() == std::byte{1} ? ParseHevcConfiguration(description, false, true).parameters :
      VideoNals(description, 0, CodecId::Hevc);
  std::array<std::vector<HevcBytes>, 3> sets;
  for (const auto nal : nals) {
    const auto type = HevcNalType(nal);
    if (type < 32 || type > 34) continue;
    if ((std::to_integer<unsigned>(nal[0]) & 1) || (std::to_integer<unsigned>(nal[1]) & 248))
      VideoUnsupported("HEVC encoder returned multilayer parameter sets");
    sets[type - 32].push_back(nal);
  }
  for (const auto& set : sets)
    if (set.empty() || set.size() > 255) VideoInvalid("HEVC encoder configuration requires bounded VPS, SPS, and PPS");
  const auto sequence = ReadHevcSequence(sets[1].front());
  const unsigned depth = config.input.pixel_format == VideoPixelFormat::P010 ? 10 : 8;
  const unsigned profile = depth == 10 ? 2 : 1;
  for (const auto nal : sets[1]) {
    const auto& input = config.input;
    const bool check_color = input.range != ColorRange::Unknown || input.primaries != ColorPrimaries::Unknown ||
        input.transfer != ColorTransfer::Unknown || input.matrix != ColorMatrix::Unknown;
    const auto sps = ReadHevcSequence(nal, check_color);
    if ((input.primaries != ColorPrimaries::Unknown && sps.primaries !=
            (input.primaries == ColorPrimaries::BT709 ? 1u : input.primaries == ColorPrimaries::BT601_525 ? 6u : 5u)) ||
        (input.transfer != ColorTransfer::Unknown && sps.transfer !=
            (input.transfer == ColorTransfer::BT709 ? 1u : input.transfer == ColorTransfer::SRGB ? 13u : 8u)) ||
        (input.matrix == ColorMatrix::BT709 && sps.matrix != 1) ||
        (input.matrix == ColorMatrix::BT601 && sps.matrix != 5 && sps.matrix != 6) ||
        (input.range != ColorRange::Unknown && sps.full_range != (input.range == ColorRange::Full)))
      VideoUnsupported("HEVC encoder did not preserve requested color signaling");
    const auto profile_id = std::to_integer<unsigned>(sps.profile[0]);
    const bool compatible = (std::to_integer<unsigned>(sps.profile[1]) & (128u >> profile)) != 0;
    if ((profile_id & 192) || ((profile_id & 31) != profile && !compatible) ||
        sps.luma_bits != depth || sps.chroma_bits != depth)
      VideoUnsupported("HEVC encoder changed the requested profile or bit depth");
    if ((config.input.width && (sps.visible_width != config.input.width || sps.visible_height != config.input.height)) ||
        sps.width > 8192 || sps.height > 8192 || sps.width != sequence.width || sps.height != sequence.height ||
        sps.left != sequence.left || sps.top != sequence.top || sps.profile != sequence.profile ||
        sps.temporal_layers != sequence.temporal_layers || sps.temporal_id_nested != sequence.temporal_id_nested)
      VideoUnsupported("HEVC parameter sets changed the requested picture geometry or stream constraints");
  }
  NalParameters parameters{true, 4, {}};
  for (const auto& group : sets)
    for (const auto nal : group) parameters.sets.emplace_back(nal.begin(), nal.end());
  return {sequence.width, sequence.height, {sequence.left, sequence.top, sequence.visible_width, sequence.visible_height},
      parameters.Record(), CodecId::Hevc};
}
}

CodecResult<VideoEncodeFormat> ReadAnnexBVideoFormat(std::span<const std::byte> parameters, CodecId codec) {
  using R = CodecResult<VideoEncodeFormat>;
  try {
    VideoEncoderConfig config;
    config.codec = codec;
    for (const auto nal : VideoNals(parameters, 0, codec)) {
      if (codec == CodecId::Hevc && HevcNalType(nal) == 33) {
        const auto sequence = ReadHevcSequence(nal);
        config.input.pixel_format = sequence.luma_bits == 10 ? VideoPixelFormat::P010 : VideoPixelFormat::NV12;
        return ReadVideoEncodeFormat(parameters, config);
      }
      if (codec == CodecId::H264 && (std::to_integer<unsigned>(nal[0]) & 31) == 7 && nal.size() >= 2) {
        const auto profile = std::to_integer<unsigned>(nal[1]);
        config.profile = profile == 66 ? H264Profile::Baseline : profile == 77 ? H264Profile::Main : H264Profile::High;
        return ReadVideoEncodeFormat(parameters, config);
      }
    }
    return R::Failure(Error(CodecErrorCode::InvalidData, "Annex B configuration has no sequence parameter set"));
  } catch (const VideoSyntaxFailure& failure) {
    return R::Failure(failure.error);
  } catch (const std::invalid_argument& failure) {
    return R::Failure(Error(CodecErrorCode::InvalidData, failure.what()));
  }
}

std::size_t VideoEncoderWindow(const VideoEncoderConfig& config) {
  return std::min<std::size_t>({config.limits.output_items, config.limits.output_bytes / config.max_packet_bytes, 32});
}

std::uint32_t VideoEncoderBFrames(const VideoEncoderConfig& config) {
  if (config.codec == CodecId::ProRes || config.codec == CodecId::Av1 || IsVpx(config.codec) ||
      (config.codec == CodecId::H264 && config.profile == H264Profile::Baseline)) return 0;
  return config.max_b_frames.value_or(static_cast<std::uint32_t>(std::min<std::size_t>(2, VideoEncoderWindow(config) - 2)));
}

CodecResult<std::size_t> ValidateVideoEncoderConfig(const VideoEncoderConfig& config) {
  using R = CodecResult<std::size_t>;
  const auto& input = config.input;
  const bool avc = config.codec == CodecId::H264;
  const bool prores = config.codec == CodecId::ProRes;
  const bool av1 = config.codec == CodecId::Av1;
  const bool vpx = IsVpx(config.codec);
#if !defined(MEDIA_HAS_VPX) && (defined(__APPLE__) || defined(_WIN32))
  if (vpx) return R::Failure(Error(CodecErrorCode::Unsupported, "VP8/VP9 encoding requires libvpx on this platform"));
#endif
#ifndef MEDIA_HAS_AOM
  if (av1) return R::Failure(Error(CodecErrorCode::Unsupported, "AV1 encoding requires libaom"));
#endif
  if (!ValidAcceleration(config.acceleration))
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Unknown encoder acceleration preference"));
  if (config.bitrate_mode != VideoBitrateMode::Automatic && config.bitrate_mode != VideoBitrateMode::Constant &&
      config.bitrate_mode != VideoBitrateMode::Variable)
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Unknown bitrate mode"));
  if (config.peak_bitrate && (*config.peak_bitrate < config.bitrate || *config.peak_bitrate > INT32_MAX ||
      config.bitrate_mode == VideoBitrateMode::Constant))
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Peak bitrate requires variable rate control and a valid upper bound"));
  if ((prores && config.bitrate_mode != VideoBitrateMode::Automatic) || ((prores || av1 || vpx) && config.peak_bitrate))
    return R::Failure(Error(CodecErrorCode::Unsupported, "Rate control is unavailable for this codec"));
  const bool ten_bit = input.pixel_format == VideoPixelFormat::P010;
  const bool p210 = input.pixel_format == VideoPixelFormat::P210;
  const bool platform_storage = config.input_storage == VideoStorage::Platform;
#if !defined(__APPLE__) || !TARGET_OS_OSX
  if (prores) return R::Failure(Error(CodecErrorCode::Unsupported, "ProRes encoding is unavailable on this platform"));
#endif
  if (config.input_storage != VideoStorage::Cpu && !platform_storage)
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Invalid video encoder storage"));
  if ((platform_storage && (!PlatformVideoSupported || input.pixel_format != PlatformVideoLayout)) ||
      (!platform_storage && input.pixel_format == VideoPixelFormat::Opaque))
    return R::Failure(Error(CodecErrorCode::Unsupported, "Video encoder storage and pixel layout are incompatible"));
  if (!input.Validate() || input.width < 2 || input.height < 2 || input.width > 8192 || input.height > 8192 ||
      input.width % 2 || input.height % 2 || !config.frame_rate_numerator || !config.frame_rate_denominator ||
      std::uint64_t(config.frame_rate_numerator) > std::uint64_t(config.frame_rate_denominator) * 240 ||
      (!prores && (!config.bitrate || config.bitrate > INT32_MAX || !config.key_frame_interval || config.key_frame_interval > INT32_MAX)) ||
      (avc && !VideoProfileId(config.profile)) || !config.max_packet_bytes || config.max_packet_bytes > INT32_MAX ||
      !config.limits.input_items || config.limits.output_items < 2 ||
      config.max_packet_bytes > config.limits.output_bytes / 2 ||
      (!avc && config.codec != CodecId::Hevc && !prores && !av1 && !vpx) ||
      (avc && config.profile == H264Profile::Baseline && config.max_b_frames.value_or(0)))
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Invalid video encoder geometry, controls, or queue bounds"));
  const bool ayuv = input.pixel_format == VideoPixelFormat::Ayuv16;
  if ((av1 || vpx) && (platform_storage || config.max_b_frames.value_or(0)))
    return R::Failure(Error(CodecErrorCode::Unsupported, "VP8, VP9 and AV1 encoding require CPU frames without reorder delay"));
  if (prores && (!ProResCodecType(config.prores_sample_entry) ||
      (IsProRes4444(config.prores_sample_entry) ? !ayuv : !p210) || platform_storage ||
      config.max_b_frames.value_or(0) || input.range == ColorRange::Full))
    return R::Failure(Error(CodecErrorCode::Unsupported, "ProRes requires video-range CPU pixels matching its sample entry"));
  if (input.visible != VideoRectangle{0, 0, input.width, input.height} || (!prores && (p210 || ayuv)) ||
      ((avc || vpx) && ten_bit) ||
      input.aspect_width != input.aspect_height || input.rotation != VideoRotation::None ||
      input.primaries == ColorPrimaries::BT2020 || input.matrix == ColorMatrix::BT2020 ||
      input.transfer == ColorTransfer::PQ || input.transfer == ColorTransfer::HLG ||
      config.max_b_frames.value_or(0) > 16)
    return R::Failure(Error(CodecErrorCode::Unsupported, "Unsupported video encoder geometry, pixel format, or B-picture bound"));
  const auto bytes = VideoImageBytes(input.width, input.height, input.pixel_format);
  if (bytes > config.limits.input_bytes || (config.max_b_frames &&
      std::size_t(*config.max_b_frames) + 2 > VideoEncoderWindow(config)))
    return R::Failure(Error(CodecErrorCode::InvalidArgument, "Video encoder queues cannot fit a picture or the requested delay window"));
  return R::Success(bytes);
}

void CopyVideoEncoderPixels(const VideoFrame& frame, VideoPixelFormat layout, std::span<std::byte> target) {
  if (frame.Storage() != VideoStorage::Cpu) throw std::invalid_argument("Expected a CPU video frame");
  const auto width = frame.format.width, height = frame.format.height;
  const auto base = std::size_t(width) * height;
  if (layout == VideoPixelFormat::Ayuv16) {
    if (frame.format.pixel_format != layout || target.size() < base * 8)
      throw std::invalid_argument("Invalid packed ProRes encoder pixel destination");
    const auto& plane = frame.planes.front();
    for (std::size_t y = 0; y < height; ++y)
      for (std::size_t x = 0; x < width; ++x)
        std::copy_n(plane.data.AsBytes().data() + y * plane.row_stride + x * plane.pixel_stride, 8,
                    target.data() + (y * width + x) * 8);
    return;
  }
  if (VideoComponentBytes(layout) == 2) {
    if (frame.format.pixel_format != layout || target.size() < VideoImageBytes(width, height, layout))
      throw std::invalid_argument("Invalid ten-bit encoder pixel destination");
    for (unsigned i = 0; i < 2; ++i) {
      const auto& plane = frame.planes[i];
      const auto bytes = plane.data.AsBytes();
      const auto columns = i ? width / 2 : width, rows = i ? VideoChromaHeight(height, layout) : height;
      const auto sample = i ? 4u : 2u;
      auto* output = target.data() + (i ? base * 2 : 0);
      for (std::size_t y = 0; y < rows; ++y) {
        const auto* row = bytes.data() + y * plane.row_stride;
        if (plane.pixel_stride == sample) {
          std::memcpy(output, row, std::size_t(columns) * sample);
          output += std::size_t(columns) * sample;
        } else for (std::size_t x = 0; x < columns; ++x) {
          std::memcpy(output, row + x * plane.pixel_stride, sample);
          output += sample;
        }
      }
    }
    return;
  }
  if (VideoComponentBytes(frame.format.pixel_format) == 2 || target.size() < base * 3 / 2)
    throw std::invalid_argument("Invalid eight-bit encoder pixel destination");
  const auto& y_plane = frame.planes[0];
  const auto y_bytes = y_plane.data.AsBytes();
  for (std::size_t y = 0; y < height; ++y) for (std::size_t x = 0; x < width; ++x)
    target[y * width + x] = y_bytes[y * y_plane.row_stride + x * y_plane.pixel_stride];
  const auto chroma = base / 4;
  for (std::size_t y = 0; y < height / 2; ++y) for (std::size_t x = 0; x < width / 2; ++x) {
    std::byte u, v;
    if (frame.format.pixel_format == VideoPixelFormat::NV12) {
      const auto& plane = frame.planes[1];
      const auto bytes = plane.data.AsBytes();
      const auto offset = y * plane.row_stride + x * plane.pixel_stride;
      u = bytes[offset]; v = bytes[offset + 1];
    } else {
      const auto& up = frame.planes[1]; const auto& vp = frame.planes[2];
      u = up.data.AsBytes()[y * up.row_stride + x * up.pixel_stride];
      v = vp.data.AsBytes()[y * vp.row_stride + x * vp.pixel_stride];
    }
    const auto index = y * (width / 2) + x;
    if (layout == VideoPixelFormat::NV12) { target[base + index * 2] = u; target[base + index * 2 + 1] = v; }
    else { target[base + index] = u; target[base + chroma + index] = v; }
  }
}

CodecResult<VideoEncodeFormat> ReadVideoEncodeFormat(std::span<const std::byte> description, const VideoEncoderConfig& config,
    bool complete_avc_color) {
  using R = CodecResult<VideoEncodeFormat>;
  if (IsVpx(config.codec)) {
    if (!description.empty()) return R::Failure(Error(CodecErrorCode::InvalidData, "Unexpected VP8/VP9 initialization data"));
    return R::Success({config.input.width, config.input.height, config.input.visible, {}, config.codec});
  }
  if (config.codec == CodecId::ProRes) {
    if (!description.empty()) return R::Failure(Error(CodecErrorCode::InvalidData, "ProRes does not use initialization data"));
    return R::Success({config.input.width, config.input.height, config.input.visible, {}, CodecId::ProRes,
        config.prores_sample_entry.empty() ? "apcn" : config.prores_sample_entry});
  }
  try {
    if (description.empty() || description.size() > 65536) VideoInvalid("Invalid video configuration size");
    if (config.codec == CodecId::Hevc) return R::Success(DescribeHevc(description, config));
    if (config.codec == CodecId::Av1) {
      const auto parsed = ParseAv1Configuration(description);
      if (!parsed.main_420 || parsed.profile != 0 || !parsed.sequence || !parsed.sequence->sdr_420 ||
          parsed.bit_depth != (config.input.pixel_format == VideoPixelFormat::P010 ? 10u : 8u) ||
          parsed.sequence->width != config.input.width || parsed.sequence->height != config.input.height)
        VideoInvalid("AV1 output does not match the encoder input");
      return R::Success({config.input.width, config.input.height, config.input.visible,
          Bytes(description.begin(), description.end()), CodecId::Av1});
    }
    AvcConfig parsed{4, {}};
    if (description[0] == std::byte{1}) {
      auto value = ParseAvc(description);
      if (!value.Succeeded()) return R::Failure(value.Error());
      parsed = std::move(value).Value();
    } else for (auto nal : VideoNals(description, 0)) {
      const auto type = std::to_integer<unsigned>(nal[0]) & 31;
      if (type == 7 || type == 8) parsed.parameters.emplace_back(nal.begin(), nal.end());
    }
    std::vector<std::span<const std::byte>> sps, pps;
    for (auto& nal : parsed.parameters) {
      if ((std::to_integer<unsigned>(nal[0]) & 31) == 7) {
        if (complete_avc_color) {
          Bytes completed;
          VideoGeometry(nal, config, &completed);
          if (!completed.empty()) nal = std::move(completed);
        }
        sps.emplace_back(nal);
      } else pps.emplace_back(nal);
    }
    if (sps.empty() || sps.size() > 31 || pps.empty() || pps.size() > 255 || sps[0].size() < 4)
      VideoInvalid("H.264 encoder configuration needs bounded SPS and PPS data");
    auto format = VideoGeometry(sps[0], config);
    for (auto nal : sps) if (VideoGeometry(nal, config) != format) VideoUnsupported("H.264 parameter sets describe different pictures");
    format.initialization_data = NalParameters{false, 4, std::move(parsed.parameters)}.Record();
    return R::Success(std::move(format));
  } catch (const VideoSyntaxFailure& failure) { return R::Failure(failure.error); }
  catch (const std::invalid_argument& failure) { return R::Failure(Error(CodecErrorCode::InvalidData, failure.what())); }
}

CodecResult<VideoEncodeFormat> ReadVideoEncodeFormatFromPacket(std::span<const std::byte> packet, const VideoEncoderConfig& config) {
  using R = CodecResult<VideoEncodeFormat>;
  try {
    Bytes description;
    for (const auto nal : VideoNals(packet, 4, config.codec)) {
      const auto header = std::to_integer<unsigned>(nal.front());
      const auto type = config.codec == CodecId::Hevc ? (header >> 1) & 63 : header & 31;
      const bool parameter = config.codec == CodecId::Hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
      if (!parameter) continue;
      if (nal.size() + 4 > 65536 - description.size())
        return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Video parameter sets exceed 64 KiB"));
      description.insert(description.end(), {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}});
      description.insert(description.end(), nal.begin(), nal.end());
    }
    return ReadVideoEncodeFormat(description, config);
  } catch (const VideoSyntaxFailure& failure) { return R::Failure(failure.error); }
  catch (const std::invalid_argument& failure) { return R::Failure(Error(CodecErrorCode::InvalidData, failure.what())); }
}

CodecResult<Bytes> NormalizeVideoEncoderPacket(std::span<const std::byte> bytes, unsigned length_size,
    std::size_t maximum, CodecId codec, bool strip_headers, const VideoEncoderConfig* avc_color_config) {
  using R = CodecResult<Bytes>;
  try {
    if (bytes.size() > maximum) return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Video packet exceeds configured byte bound"));
    Bytes result;
    const bool hevc = codec == CodecId::Hevc;
    for (auto nal : VideoNals(bytes, length_size, codec)) {
      const auto type = hevc ? HevcNalType(nal) : std::to_integer<unsigned>(nal[0]) & 31;
      // AVC base pictures decode independently of their optional, validated extension prefix.
      if (!hevc && type == 14) continue;
      if (strip_headers && (hevc ? type >= 32 && type <= 35 : type >= 7 && type <= 9)) continue;
      Bytes completed;
      if (!hevc && type == 7 && avc_color_config) {
        VideoGeometry(nal, *avc_color_config, &completed);
        if (!completed.empty()) nal = completed;
      }
      if (result.size() > maximum || maximum - result.size() < 4 || nal.size() > maximum - result.size() - 4)
        return R::Failure(Error(CodecErrorCode::ResourceExhausted, "Normalized video packet exceeds configured byte bound"));
      const auto size = static_cast<std::uint32_t>(nal.size());
      for (auto shift : {24, 16, 8, 0}) result.push_back(std::byte(size >> shift));
      result.insert(result.end(), nal.begin(), nal.end());
    }
    return R::Success(std::move(result));
  } catch (const VideoSyntaxFailure& failure) { return R::Failure(failure.error); }
  catch (const std::invalid_argument& failure) { return R::Failure(Error(CodecErrorCode::InvalidData, failure.what())); }
}

CodecResult<VideoEncoderPicture> InspectVideoEncoderPacket(const EncodedPacket& packet, const VideoEncodeFormat& format) {
  using R = CodecResult<VideoEncoderPicture>;
  if (format.codec == CodecId::Vp8) {
    const auto bytes = packet.data.AsBytes();
    const auto tag = bytes.empty() ? 0u : std::to_integer<unsigned>(bytes.front());
    if (bytes.size() < 3 || !(tag & 0x10) || (tag & 0x0e) > 6)
      return R::Failure(Error(CodecErrorCode::InvalidData, "Expected a visible VP8 picture"));
    const bool key = (tag & 1) == 0;
    if (key && (bytes.size() < 10 || bytes[3] != std::byte{0x9d} || bytes[4] != std::byte{1} || bytes[5] != std::byte{0x2a} ||
        (Number<std::uint16_t>(bytes, 6, true) & 0x3fff) != format.width ||
        (Number<std::uint16_t>(bytes, 8, true) & 0x3fff) != format.height))
      return R::Failure(Error(CodecErrorCode::InvalidData, "Invalid VP8 key frame or dimensions"));
    return R::Success({.key_frame = key});
  }
  if (format.codec == CodecId::Vp9) {
    const auto bytes = packet.data.AsBytes();
    const auto visible = Vp9PacketDisplays(bytes);
    if (!visible.Succeeded()) return R::Failure(visible.Error());
    if (!visible.Value()) return R::Failure(Error(CodecErrorCode::InvalidData, "VP9 output has no visible picture"));
    const bool key = (std::to_integer<unsigned>(bytes.front()) & 0x0c) == 0;
    if (key && (bytes.size() < 9 || bytes[1] != std::byte{0x49} || bytes[2] != std::byte{0x83} || bytes[3] != std::byte{0x42}))
      return R::Failure(Error(CodecErrorCode::InvalidData, "Invalid VP9 key frame sync code"));
    return R::Success({.key_frame = key});
  }
  if (format.codec == CodecId::ProRes) {
    const auto header = ValidateProResFrame(packet.data.AsBytes(), format.width, format.height, IsProRes4444(format.sample_entry));
    if (!header.Succeeded()) return R::Failure(header.Error());
    return R::Success({.key_frame = true});
  }
  try {
    if (format.codec == CodecId::Av1) {
      const auto info = InspectAv1Packet(packet.data.AsBytes());
      if (info.pictures != 1 || info.spatial_layers) VideoInvalid("AV1 encoder returned an invalid temporal unit");
      return R::Success({.key_frame = info.sync});
    }
    if (format.codec == CodecId::Hevc) {
      const auto parameters = ParseHevcConfiguration(format.initialization_data, true, true).parameters;
      const auto bytes = packet.data.AsBytes();
      VideoEncoderPicture picture{InspectHevc(bytes, 4, false, true).Idr(), false, false};
      for (const auto nal : VideoNals(bytes, 4, CodecId::Hevc)) {
        const auto type = HevcNalType(nal);
        if (type < 32 && (std::to_integer<unsigned>(nal[2]) & 128))
          picture.b_frame = HevcSliceIsB(nal, parameters);
        if (type >= 32 && type <= 35) picture.headers = true;
        if (type >= 32 && type <= 34 && std::ranges::none_of(parameters,
            [nal](auto parameter) { return std::ranges::equal(nal, parameter); }))
          VideoUnsupported("HEVC parameter sets changed inside the stream");
      }
      if (picture.key_frame && picture.b_frame) VideoInvalid("HEVC IDR cannot be a B picture");
      return R::Success(picture);
    }
    const auto config = ParseAvc(format.initialization_data);
    if (!config.Succeeded()) return R::Failure(config.Error());
    VideoEncoderPicture picture;
    unsigned starts = 0, slices = 0;
    for (auto nal : VideoNals(packet.data.AsBytes(), 4)) {
      const auto type = std::to_integer<unsigned>(nal[0]) & 31;
      picture.headers |= type == 7 || type == 8 || type == 9 || type == 14;
      if (type == 7 || type == 8) {
        bool found = false;
        for (const auto& parameter : config->parameters)
          if (std::ranges::equal(parameter, nal)) found = true;
        if (!found) VideoUnsupported("H.264 parameter sets changed inside the stream");
      }
      if (type != 1 && type != 5) continue;
      VideoBits bits(nal);
      if (!bits.Unsigned()) ++starts;
      const auto slice = bits.Unsigned();
      if (slice > 9 || slice % 5 > 2) VideoUnsupported("Unsupported H.264 picture coding type");
      picture.key_frame |= type == 5; picture.b_frame |= slice % 5 == 1; ++slices;
    }
    if (!slices || starts != 1 || (picture.key_frame && picture.b_frame)) VideoInvalid("H.264 access unit must contain exactly one complete picture");
    return R::Success(picture);
  } catch (const VideoSyntaxFailure& failure) { return R::Failure(failure.error); }
  catch (const std::invalid_argument& failure) { return R::Failure(Error(CodecErrorCode::InvalidData, failure.what())); }
}
} // namespace huxerui::media::detail
