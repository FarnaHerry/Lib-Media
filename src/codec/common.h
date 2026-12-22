#pragma once

#include <huxerui/media_codec.h>

namespace huxerui::media::detail {
inline bool ValidAcceleration(VideoAcceleration preference) {
  return preference == VideoAcceleration::Automatic || preference == VideoAcceleration::PreferHardware ||
         preference == VideoAcceleration::PreferSoftware;
}

inline bool IsVpx(CodecId codec) {
  return codec == CodecId::Vp8 || codec == CodecId::Vp9;
}

struct AacConfig {
  std::uint32_t sample_rate;
  std::uint32_t channels;
};

CodecError Error(CodecErrorCode code, std::string message, std::string platform = {});

BufferReference Own(Bytes bytes);

// Checks the VP9 profile and superframe index and reports whether the packet displays a picture.
CodecResult<bool> Vp9PacketDisplays(std::span<const std::byte> bytes);

// Reads the shared two-byte AAC-LC description used by encoder output and decoder input.
CodecResult<AacConfig> ParseAac(std::span<const std::byte> bytes);
struct AvcConfig {
  unsigned length_size;
  std::vector<Bytes> parameters;
};
// Reads the shared bounded avcC description used by encoder output and decoder input.
CodecResult<AvcConfig> ParseAvc(std::span<const std::byte> bytes, bool in_band = false);

// Checks the frame header for the requested progressive ProRes family.
bool IsProRes4444(std::string_view entry);

std::uint32_t ProResCodecType(std::string_view entry);

CodecResult<void> ValidateProResFrame(std::span<const std::byte> bytes, std::uint32_t width, std::uint32_t height, bool chroma444 = false);
} // namespace huxerui::media::detail
