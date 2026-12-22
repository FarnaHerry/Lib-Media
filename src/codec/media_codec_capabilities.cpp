#include "codec/capabilities.h"

#include <array>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

namespace huxerui::media {
namespace {
using detail::CapabilityKind;
template<class T> void Query(CapabilityKind kind, std::function<void(CodecResult<T>)> completion,
                            detail::CapabilitiesQuery query = {}) {
  detail::RunCapabilitiesQuery(kind, [completion = std::move(completion)](detail::CapabilityResult result) mutable {
    if (!completion) return;
    if (!result.Succeeded()) completion(CodecResult<T>::Failure(std::move(result).Error()));
    else if (auto* value = std::get_if<T>(&result.Value())) completion(CodecResult<T>::Success(std::move(*value)));
    else completion(CodecResult<T>::Failure(detail::Error(CodecErrorCode::PlatformFailure, "Platform returned the wrong capability snapshot")));
  }, std::move(query));
}

template<class T> void Snapshot(CapabilityKind kind, T value, std::function<void(CodecResult<T>)> completion,
                                const char* unavailable = nullptr) {
  Query(kind, std::move(completion), [value = std::move(value), unavailable](CapabilityKind) mutable {
    detail::CapabilitySnapshot result = std::move(value);
    if (unavailable) detail::SetUnavailable(result, unavailable);
    return detail::CapabilityResult::Success(std::move(result));
  });
}

template<class T> auto VideoProbe(T value, VideoPixelFormat format, std::function<void(CodecResult<T>)> completion) {
  return [value = std::move(value), format, completion = std::move(completion)](CodecResult<void> result) mutable {
    if (!completion) return;
    if (result.Succeeded()) {
      value.availability = CodecSupport::Supported;
      for (auto& pixel : value.pixel_formats)
        if (pixel.value == format) pixel.support = CodecSupport::Supported;
    } else if (result.Error().code == CodecErrorCode::InvalidArgument) {
      return completion(CodecResult<T>::Failure(std::move(result).Error()));
    } else value.diagnostic = std::move(result).Error().message;
    completion(CodecResult<T>::Success(std::move(value)));
  };
}

template<class T> void AlacLayouts(T& audio) {
  audio.library_limits.channels = CodecUIntRange{1, 6, 1};
  audio.channel_layouts.push_back({AudioChannelLayout::Surround51Back});
#ifdef MEDIA_HAS_ALAC
  audio.hardware_acceleration = CodecSupport::Unsupported;
#endif
}

template<class T> void Surround(T& audio, bool side) {
  audio.library_limits.channels = CodecUIntRange{1, 8, 1};
  audio.channel_layouts.push_back({AudioChannelLayout::Surround51Back, CodecSupport::Supported});
  if (side) audio.channel_layouts.push_back({AudioChannelLayout::Surround51Side, CodecSupport::Supported});
  audio.channel_layouts.push_back({AudioChannelLayout::Surround71, CodecSupport::Supported});
}
}

void AudioDecoder::QueryCapabilities(std::function<void(CodecResult<AudioDecoderCapabilities>)> completion) {
  Query(detail::CapabilityKind::AudioDecoder, std::move(completion));
}

void AudioDecoder::QueryCapabilities(CodecId codec, std::function<void(CodecResult<AudioDecoderCapabilities>)> completion) {
  if (codec == CodecId::Aac) {
    QueryCapabilities(std::move(completion));
    return;
  }
  auto audio = std::get<AudioDecoderCapabilities>(detail::DefaultCapabilities(detail::CapabilityKind::AudioDecoder));
  AudioDecoderConfig config{.output = {48000, AudioSampleFormat::S16}, .codec = codec};
  audio.sample_rates.clear();
  switch (codec) {
    case CodecId::Opus: {
      constexpr std::array<std::uint8_t, 19> head{'O','p','u','s','H','e','a','d',1,2,0,0,0x80,0xbb};
      const auto bytes = std::as_bytes(std::span(head));
      config.initialization_data.assign(bytes.begin(), bytes.end());
#ifdef MEDIA_HAS_OPUS
      Surround(audio, false);
      audio.availability = CodecSupport::Supported;
#endif
      audio.sample_rates = {{48000}};
      audio.library_limits.sample_rate = CodecUIntRange{48000, 48000, 1};
      break;
    }
    case CodecId::Flac:
      config.initialization_data.resize(34);
      config.initialization_data[0] = config.initialization_data[2] = std::byte{16};
      // STREAMINFO geometry is 48 kHz, two channels, 16 bits and a 4096-sample block.
      config.initialization_data[10] = std::byte{0x0b};
      config.initialization_data[11] = std::byte{0xb8};
      config.initialization_data[12] = std::byte{0x02};
      config.initialization_data[13] = std::byte{0xf0};
      audio.sample_rates = {{44100}, {48000}, {96000}, {192000}};
      audio.library_limits.sample_rate = CodecUIntRange{1, 655350, 1};
      Surround(audio, true);
      break;
    case CodecId::Mp3:
      audio.sample_rates = {{8000}, {11025}, {12000}, {16000}, {22050}, {24000}, {32000}, {44100}, {48000}};
      audio.library_limits.sample_rate = CodecUIntRange{8000, 48000, 1};
      break;
    case CodecId::Alac: {
      constexpr std::array<std::uint8_t, 24> cookie{0,0,16,0,0,16,40,10,14,2,0,255,0,0,0,0,0,0,0,0,0,0,187,128};
      const auto bytes = std::as_bytes(std::span(cookie));
      config.initialization_data.assign(bytes.begin(), bytes.end());
      audio.sample_rates = {{44100}, {48000}, {96000}};
      audio.library_limits.sample_rate.reset();
      AlacLayouts(audio);
#if !defined(__APPLE__) && !defined(MEDIA_HAS_ALAC)
      return Snapshot(CapabilityKind::AudioDecoder, std::move(audio), std::move(completion), "No ALAC decoder enabled");
#endif
      break;
    }
    case CodecId::Vorbis:
      Surround(audio, false);
      detail::SetSupport(audio.sample_formats, CodecSupport::Supported);
      detail::SetSupport(audio.packings, CodecSupport::Supported);
      detail::SetSupport(audio.channel_layouts, CodecSupport::Supported);
      audio.availability = CodecSupport::Supported;
      audio.hardware_acceleration = CodecSupport::Unsupported;
      audio.sample_rates = {{44100}, {48000}};
      audio.library_limits.sample_rate.reset();
      return Snapshot(CapabilityKind::AudioDecoder, std::move(audio), std::move(completion));
    case CodecId::Ac3: case CodecId::Eac3: case CodecId::Dts:
      audio.library_limits = {};
      return Snapshot(CapabilityKind::AudioDecoder, std::move(audio), std::move(completion), "No built-in decoder for this imported codec");
    default: break;
  }
  Probe(config, [audio = std::move(audio), rate = config.output.sample_rate, codec,
                 completion = std::move(completion)](CodecResult<void> result) mutable {
    if (codec == CodecId::Flac) audio.availability = CodecSupport::Supported;
    if (completion) completion(detail::ApplyAudioProbe(std::move(audio), rate, std::move(result)));
  });
}

void VideoDecoder::QueryCapabilities(std::function<void(CodecResult<VideoDecoderCapabilities>)> completion) {
  Query(detail::CapabilityKind::VideoDecoder, std::move(completion));
}

void VideoDecoder::QueryCapabilities(CodecId codec, std::function<void(CodecResult<VideoDecoderCapabilities>)> completion) {
  if (codec == CodecId::H264) return QueryCapabilities(std::move(completion));
  auto video = std::get<VideoDecoderCapabilities>(detail::DefaultCapabilities(CapabilityKind::VideoDecoder));
  video.profiles.clear();
  VideoDecoderConfig config{.width = 320, .height = 240, .codec = codec};
#if defined(__APPLE__) && !defined(MEDIA_HAS_VPX)
  if (codec == CodecId::Vp8)
    return Snapshot(CapabilityKind::VideoDecoder, std::move(video), std::move(completion), "VP8 decoding is unavailable on this platform");
#endif
#ifdef MEDIA_HAS_AOM
  if (codec == CodecId::Av1) video.hardware_acceleration = CodecSupport::Unsupported;
#endif
#if defined(__APPLE__) && defined(MEDIA_HAS_VPX)
  if (codec == CodecId::Vp8) video.hardware_acceleration = CodecSupport::Unsupported;
#endif
  if (codec == CodecId::Hevc || codec == CodecId::Av1 || codec == CodecId::ProRes)
    video.pixel_formats.push_back({VideoPixelFormat::P010});
  if (codec == CodecId::Hevc) {
    // Main 8, 320x240. Some adapters require a full VPS/SPS/PPS even for a capability probe.
    constexpr std::uint8_t record[]{
        0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0xb0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c, 0xf0,
        0x00, 0xfc, 0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18,
        0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00,
        0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x3c, 0x17, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00,
        0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03,
        0x00, 0x00, 0x03, 0x00, 0x3c, 0xa0, 0x0a, 0x08, 0x0f, 0x16, 0x20, 0x5e, 0xe4, 0x59,
        0x14, 0xbf, 0xf2, 0xe7, 0xf1, 0x3f, 0xac, 0x05, 0xa8, 0x10, 0x10, 0x10, 0x04, 0xa2,
        0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc0, 0x72, 0xf0, 0x53, 0x24,
    };
    const auto bytes = std::as_bytes(std::span(record));
    config.initialization_data.assign(bytes.begin(), bytes.end());
  } else if (codec == CodecId::Av1) {
    config.initialization_data = {std::byte{0x81}, {}, std::byte{0x0c}, {}};
  } else if (codec == CodecId::ProRes) {
#if defined(__APPLE__) && TARGET_OS_OSX
    video.pixel_formats.push_back({VideoPixelFormat::P210});
    video.pixel_formats.push_back({VideoPixelFormat::Ayuv16});
#elif !defined(__APPLE__)
    return Snapshot(CapabilityKind::VideoDecoder, std::move(video), std::move(completion), "ProRes decoding requires VideoToolbox");
#endif
  }
  Probe(config, VideoProbe(std::move(video), config.output, std::move(completion)));
}

void AudioEncoder::QueryCapabilities(std::function<void(CodecResult<AudioEncoderCapabilities>)> completion) {
  Query(detail::CapabilityKind::AudioEncoder, std::move(completion));
}

void AudioEncoder::QueryCapabilities(CodecId codec, std::function<void(CodecResult<AudioEncoderCapabilities>)> completion) {
  if (codec == CodecId::Aac) return QueryCapabilities(std::move(completion));
  auto audio = std::get<AudioEncoderCapabilities>(detail::DefaultCapabilities(CapabilityKind::AudioEncoder));
  if (codec == CodecId::Vorbis || codec == CodecId::Alac) {
    audio.sample_rates = {{8000}, {44100}, {48000}, {96000}, {192000}};
    audio.library_limits.sample_rate = CodecUIntRange{8000, 192000, 1};
    audio.library_limits.bitrate.reset();
    if (codec == CodecId::Alac) {
      AlacLayouts(audio);
#if !defined(__APPLE__) && !defined(MEDIA_HAS_ALAC)
      return Snapshot(CapabilityKind::AudioEncoder, std::move(audio), std::move(completion), "No ALAC encoder enabled");
#endif
    } else {
      audio.hardware_acceleration = CodecSupport::Unsupported;
      audio.sample_formats.push_back({AudioSampleFormat::F32});
      audio.channel_layouts.push_back({AudioChannelLayout::Surround51Back});
      audio.channel_layouts.push_back({AudioChannelLayout::Surround71});
      audio.library_limits.channels = CodecUIntRange{1, 8, 1};
#ifndef MEDIA_HAS_VORBIS_ENCODER
      return Snapshot(CapabilityKind::AudioEncoder, std::move(audio), std::move(completion), "Vorbis encoding requires libvorbisenc");
#endif
    }
    AudioEncoderConfig config{.input = {48000, AudioSampleFormat::S16}, .codec = codec};
    return Probe(config, [audio = std::move(audio), completion = std::move(completion)](CodecResult<void> result) mutable {
      if (completion) completion(detail::ApplyAudioProbe(std::move(audio), 48000, std::move(result)));
    });
  }
  if (codec == CodecId::Opus) {
#ifdef MEDIA_HAS_OPUS
    Surround(audio, false);
    audio.hardware_acceleration = CodecSupport::Unsupported;
#endif
    audio.sample_rates = {{48000}};
    audio.library_limits.sample_rate = CodecUIntRange{48000, 48000, 1};
    audio.library_limits.bitrate = CodecUIntRange{6000, 510000, 1};
#if defined(_WIN32) && !defined(MEDIA_HAS_OPUS)
    return Snapshot(CapabilityKind::AudioEncoder, std::move(audio), std::move(completion), "Opus encoding requires libopus on Windows");
#endif
    AudioEncoderConfig config{.input = {48000, AudioSampleFormat::S16}, .bitrate = 96000, .codec = codec};
    return Probe(config, [audio = std::move(audio), completion = std::move(completion)](CodecResult<void> result) mutable {
      if (completion) completion(detail::ApplyAudioProbe(std::move(audio), 48000, std::move(result)));
    });
  }
  audio.hardware_acceleration = CodecSupport::Unsupported;
  const char* unavailable = nullptr;
  if (codec == CodecId::Flac) {
    audio.sample_formats.push_back({AudioSampleFormat::F32});
    Surround(audio, true);
    audio.sample_rates = {{8000}, {44100}, {48000}, {96000}, {192000}};
    audio.library_limits.sample_rate = CodecUIntRange{8000, 192000, 1};
    audio.library_limits.bitrate.reset();
#ifndef MEDIA_HAS_FLAC_ENCODER
    unavailable = "FLAC encoding requires libFLAC";
#endif
  } else if (codec == CodecId::Mp3) {
    audio.sample_rates = {{32000}, {44100}, {48000}};
    audio.library_limits.sample_rate = CodecUIntRange{32000, 48000, 1};
    audio.library_limits.bitrate = CodecUIntRange{32000, 320000, 1};
#ifndef MEDIA_HAS_MP3_ENCODER
    unavailable = "MP3 encoding requires libmp3lame";
#endif
  } else {
    audio.library_limits = {};
    unavailable = "Unsupported audio encoder";
  }
  audio.availability = CodecSupport::Supported;
  detail::SetSupport(audio.sample_formats, CodecSupport::Supported);
  detail::SetSupport(audio.packings, CodecSupport::Supported);
  detail::SetSupport(audio.channel_layouts, CodecSupport::Supported);
  detail::SetSupport(audio.sample_rates, CodecSupport::Supported);
  Snapshot(CapabilityKind::AudioEncoder, std::move(audio), std::move(completion), unavailable);
}

void VideoEncoder::QueryCapabilities(std::function<void(CodecResult<VideoEncoderCapabilities>)> completion) {
  Query(detail::CapabilityKind::VideoEncoder, std::move(completion));
}

void VideoEncoder::QueryCapabilities(CodecId codec, std::function<void(CodecResult<VideoEncoderCapabilities>)> completion) {
  if (codec == CodecId::H264) return QueryCapabilities(std::move(completion));
  auto video = std::get<VideoEncoderCapabilities>(detail::DefaultCapabilities(CapabilityKind::VideoEncoder));
  video.profiles.clear();
  VideoEncoderConfig config{.input = {320, 240, {0, 0, 320, 240}}, .codec = codec};
  if (detail::IsVpx(codec)) {
    config.bitrate = 500000;
#ifdef MEDIA_HAS_VPX
    video.hardware_acceleration = CodecSupport::Unsupported;
#elif defined(__APPLE__) || defined(_WIN32)
    return Snapshot(CapabilityKind::VideoEncoder, std::move(video), std::move(completion), "VP8/VP9 encoding requires libvpx on this platform");
#endif
  } else if (codec == CodecId::ProRes) {
    video.pixel_formats = {{VideoPixelFormat::P210}, {VideoPixelFormat::Ayuv16}};
    video.library_limits.bitrate.reset();
    config.input.pixel_format = VideoPixelFormat::P210;
#if !defined(__APPLE__) || !TARGET_OS_OSX
    return Snapshot(CapabilityKind::VideoEncoder, std::move(video), std::move(completion), "ProRes encoding requires macOS");
#endif
  } else if (codec == CodecId::Hevc || codec == CodecId::Av1) {
    video.pixel_formats.push_back({VideoPixelFormat::P010});
    if (codec == CodecId::Hevc) config.max_b_frames.reset();
    if (codec == CodecId::Av1) {
      video.hardware_acceleration = CodecSupport::Unsupported;
#ifndef MEDIA_HAS_AOM
      return Snapshot(CapabilityKind::VideoEncoder, std::move(video), std::move(completion), "AV1 encoding requires libaom");
#endif
    }
  } else return Snapshot(CapabilityKind::VideoEncoder, std::move(video), std::move(completion), "Unsupported video encoder");
  Probe(config, VideoProbe(std::move(video), config.input.pixel_format, std::move(completion)));
}
} // namespace huxerui::media
