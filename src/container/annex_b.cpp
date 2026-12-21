#include "annex_b.h"
#include "mp4.h"

#include "codec/encoder/format.h"
#include "codec/hevc.h"

namespace huxerui::media::detail {
namespace {
constexpr auto Invalid = ContainerErrorCode::InvalidData;
constexpr auto Unsupported = ContainerErrorCode::Unsupported;
constexpr std::array StartCode{std::byte{}, std::byte{}, std::byte{}, std::byte{1}};

class AnnexBReader final : public IndexedImport {
public:
  AnnexBReader(ContainerInput source, CodecId codec) : IndexedImport(std::move(source), ContainerFormat::AnnexB) {
    auto data = ReadImportBytes(input);
    const auto units = SplitAnnexB(data);
    const auto nals = std::span(units);
    AnnexBTrack video(codec);
    std::size_t first = 0;
    bool picture = false;
    for (std::size_t i = 0; i < nals.size(); ++i) {
      const auto nal = nals[i].bytes;
      const bool begins = video.StartsPicture(nal);
      if (picture && (begins || video.Prefix(nal))) {
        if (auto packet = video.Convert(nals.subspan(first, i - first), 1)) Add(std::move(*packet), nals[first].offset);
        first = i;
        picture = false;
      }
      picture |= begins;
    }
    if (auto packet = video.Convert(nals.subspan(first), 1)) Add(std::move(*packet), nals[first].offset);
    tracks.push_back({.id = 1, .kind = TrackKind::Video, .descriptions = video.Descriptions()});
    Complete();
  }
};
} // namespace

std::vector<AnnexBNal> SplitAnnexB(ByteView bytes) {
  std::vector<AnnexBNal> nals;
  std::size_t zeros = 0, start = 0, offset = 0;
  const auto add = [&](std::size_t end) {
    if (end <= start) Fail(Invalid, "Empty Annex B NAL unit");
    if (nals.size() == MaxContainerSamples) Fail(ContainerErrorCode::LimitExceeded, "Annex B NAL count exceeds its limit");
    nals.push_back({bytes.subspan(start, end - start), offset});
  };
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    if (bytes[i] == std::byte{}) { ++zeros; continue; }
    if (bytes[i] == std::byte{1} && zeros >= 2) {
      if (start) add(i - zeros);
      else if (i != zeros) Fail(Invalid, "Bytes precede the first Annex B start code");
      start = i + 1;
      offset = i - zeros;
    }
    zeros = 0;
  }
  if (!start) Fail(Invalid, "Missing Annex B start code");
  add(bytes.size() - zeros);
  return nals;
}

std::optional<CodecId> LooksLikeAnnexB(ByteView bytes) {
  std::size_t zeros = 0;
  bool began = false;
  for (std::size_t i = 0; i + 1 < bytes.size(); ++i) {
    if (bytes[i] == std::byte{}) { ++zeros; continue; }
    if (bytes[i] == std::byte{1} && zeros >= 2) {
      if (!began && i != zeros) return {};
      began = true;
      const auto header = std::to_integer<unsigned>(bytes[i + 1]);
      if ((header & 0x9f) == 7) return CodecId::H264;
      if (header == 0x42 && i + 2 < bytes.size() && (std::to_integer<unsigned>(bytes[i + 2]) & 7))
        return CodecId::Hevc;
    }
    zeros = 0;
  }
  return {};
}

unsigned AnnexBTrack::Type(ByteView nal) const {
  if (codec_ == CodecId::Hevc) {
    try { return HevcNalType(nal); }
    catch (const std::invalid_argument& error) { Fail(Invalid, error.what()); }
  }
  const auto header = Number<std::uint8_t>(nal);
  const auto type = header & 31;
  if ((header & 128) || !type || type > 12 || (type >= 2 && type <= 4))
    Fail(Unsupported, "Unsupported Annex B AVC NAL unit");
  return type;
}

bool AnnexBTrack::Picture(unsigned type) const {
  return codec_ == CodecId::Hevc ? type <= 31 : type == 1 || type == 5;
}

bool AnnexBTrack::Parameter(unsigned type) const {
  return codec_ == CodecId::Hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
}

bool AnnexBTrack::StartsPicture(ByteView nal) const {
  return Picture(Type(nal)) && (Number<std::uint8_t>(nal, codec_ == CodecId::Hevc ? 2 : 1) & 128);
}

bool AnnexBTrack::Prefix(ByteView nal) const {
  const auto type = Type(nal);
  return Parameter(type) || (codec_ == CodecId::Hevc ? type == 35 || type == 39 : type == 6 || type == 9);
}

std::optional<ContainerPacket> AnnexBTrack::Convert(std::span<const AnnexBNal> nals, std::uint32_t track) {
  Bytes packet;
  bool picture = false, key = false;
  for (const auto& entry : nals) {
    const auto nal = entry.bytes;
    const auto type = Type(nal);
    if (Parameter(type)) {
      try {
        changed_ |= parameters_.Update(nal);
      } catch (const std::invalid_argument& error) {
        Fail(Invalid, error.what());
      }
      continue;
    }
    if (type == (codec_ == CodecId::Hevc ? 35 : 9)) continue;
    if (Picture(type)) {
      if (StartsPicture(nal)) {
        if (picture) Fail(Unsupported, "Expected one picture per imported video access unit");
        picture = true;
        key = codec_ == CodecId::Hevc ? type >= 16 && type <= 21 : type == 5;
      } else if (!picture) Fail(Invalid, "Annex B access unit starts inside a picture");
    }
    if (packet.size() > MaxContainerPacket - 4 || nal.size() > MaxContainerPacket - 4 - packet.size())
      Fail(ContainerErrorCode::LimitExceeded, "Annex B access unit exceeds its byte limit");
    Put(packet, static_cast<std::uint32_t>(nal.size()));
    Append(packet, nal);
  }
  if (!picture) return {};
  if (changed_ || descriptions_.empty()) {
    if (!descriptions_.empty() && !key) Fail(Unsupported, "New video parameters require a random-access picture");
    if (descriptions_.size() >= MaxMp4Descriptions) Fail(ContainerErrorCode::LimitExceeded, "Too many video configurations");
    Bytes parameters;
    for (const auto& set : parameters_.sets) {
      if (parameters.size() + set.size() + StartCode.size() > 65536)
        Fail(ContainerErrorCode::LimitExceeded, "Annex B configuration exceeds 64 KiB");
      Append(parameters, StartCode);
      Append(parameters, set);
    }
    auto format = ReadAnnexBVideoFormat(parameters, codec_);
    if (!format.Succeeded()) Fail(Unsupported, format.Error().message);
    auto value = std::move(format).Value();
    descriptions_.push_back({.codec = codec_, .framing = PacketFraming::LengthPrefixedNals,
        .initialization_data = std::move(value.initialization_data), .coded_width = value.width,
        .coded_height = value.height, .visible = value.visible, .sample_entry = codec_ == CodecId::Hevc ? "hvc1" : "avc1"});
    changed_ = false;
  }
  return ContainerPacket{.track_id = track, .data = Own(std::move(packet)), .sync_sample = key,
      .sample_description_index = static_cast<std::uint32_t>(descriptions_.size())};
}

bool AnnexBTrack::IsReordered(const ContainerPacket& packet) const {
  const auto& description = descriptions_.back();
  const VideoEncodeFormat format{*description.coded_width, *description.coded_height, *description.visible,
      description.initialization_data, codec_};
  const auto info = InspectVideoEncoderPacket({packet.data, packet.pts.value_or(MediaTimestamp{}), packet.dts, packet.duration,
      packet.sync_sample.value_or(false)}, format);
  if (!info.Succeeded()) Fail(Invalid, info.Error().message);
  return info->b_frame;
}

void ValidateAnnexB(std::span<const MediaTrack> tracks) {
  if (tracks.size() != 1 || tracks.front().kind != TrackKind::Video || tracks.front().rotation != VideoRotation::None)
    Fail(Unsupported, "Annex B requires one unrotated video track");
  const auto& descriptions = tracks.front().descriptions;
  for (const auto& description : descriptions) {
    if ((description.codec != CodecId::Hevc && description.codec != CodecId::H264) ||
        description.codec != descriptions.front().codec || description.framing != PacketFraming::LengthPrefixedNals)
      Fail(Unsupported, "Annex B requires length-prefixed AVC or HEVC");
    try {
      NalParameters::Read(description.codec, description.initialization_data);
    } catch (const std::invalid_argument& error) {
      Fail(ContainerErrorCode::InvalidArgument, error.what());
    }
  }
}

namespace {
class AnnexBWriter final : public ContainerWriter {
public:
  using ContainerWriter::ContainerWriter;

  std::optional<std::uint32_t> Write(std::uint32_t, const ContainerPacket& packet) override {
    const auto& description = tracks.front().descriptions.at(packet.sample_description_index - 1);
    const auto codec = description.codec;
    const bool hevc = codec == CodecId::Hevc;
    const auto bytes = packet.data.AsBytes();
    const bool boundary = index_ != packet.sample_description_index;
    const auto& source = boundary ? description.initialization_data : record_;
    const auto length = (Number<std::uint8_t>(source, hevc ? 21 : 4) & 3) + 1;
    const bool key = hevc ? HevcRandomAccess(bytes, length, false, Invalid) : AvcIdr(bytes, length, Invalid);
    if (boundary && !key) Fail(Invalid, "Annex B requires a random-access picture at each configuration boundary");
    try {
      auto update = ExtractParameters(codec, source, bytes);
      if (!update.configuration.empty() && !key) Fail(Unsupported, "Video parameters changed outside random access");
      if (!update.configuration.empty()) record_ = std::move(update.configuration);
      else if (boundary) record_ = source;
      index_ = packet.sample_description_index;
      // Repeat the active parameter sets before each random-access picture, after any delimiter.
      bool insert = key;
      ByteView picture = update.picture;
      while (!picture.empty()) {
        unsigned size = 0;
        for (auto byte : picture.first(length)) size = (size << 8) | std::to_integer<unsigned>(byte);
        const auto nal = picture.subspan(length, size);
        if (insert && (hevc ? HevcNalType(nal) != 35 : (Number<std::uint8_t>(nal) & 31) != 9)) {
          const auto params = NalParameters::Read(codec, record_);
          if (!params.Complete()) Fail(Invalid, "Random-access picture lacks parameter sets");
          for (const auto& set : params.sets) { output.Write(StartCode); output.Write(set); }
          insert = false;
        }
        output.Write(StartCode);
        output.Write(nal);
        picture = picture.subspan(length + size);
      }
      return {};
    } catch (const std::invalid_argument& error) {
      Fail(Invalid, error.what());
    }
  }

  void Finish() override {
    if (!index_) Fail(Invalid, "Annex B output requires a coded picture");
  }

private:
  std::uint32_t index_ = 0;
  Bytes record_;
};
}

std::unique_ptr<ContainerWriter> OpenAnnexBWriter(ContainerOutput output, std::span<const MediaTrack> tracks) {
  return std::make_unique<AnnexBWriter>(std::move(output), tracks);
}

std::unique_ptr<ContainerReader> OpenAnnexBReader(ContainerInput input, CodecId codec) {
  return std::make_unique<AnnexBReader>(std::move(input), codec);
}

} // namespace huxerui::media::detail
