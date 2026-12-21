#pragma once

#include "import.h"
#include "codec/nal.h"

namespace huxerui::media::detail {

struct AnnexBNal {
  ByteView bytes;
  std::size_t offset;
};
std::vector<AnnexBNal> SplitAnnexB(ByteView bytes);

class AnnexBTrack {
public:
  explicit AnnexBTrack(CodecId codec) : codec_(codec), parameters_{codec == CodecId::Hevc, 4, {}} {}

  bool StartsPicture(ByteView nal) const;

  bool Prefix(ByteView nal) const;

  std::optional<ContainerPacket> Convert(std::span<const AnnexBNal> nals, std::uint32_t track);

  const std::vector<MediaSampleDescription>& Descriptions() const { return descriptions_; }

  bool IsReordered(const ContainerPacket& packet) const;

private:
  unsigned Type(ByteView nal) const;

  bool Picture(unsigned type) const;

  bool Parameter(unsigned type) const;
  CodecId codec_;
  NalParameters parameters_;
  bool changed_ = false;
  std::vector<MediaSampleDescription> descriptions_;
};

} // namespace huxerui::media::detail
