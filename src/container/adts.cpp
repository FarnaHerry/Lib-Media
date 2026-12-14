#include "audio_import.h"

#include "codec/common.h"
#include "framed_audio.h"

#include <array>

namespace huxerui::media::detail {

namespace {

class AdtsReader final : public ContainerReader {
public:
  AdtsReader(ContainerInput source, std::optional<MediaAudioMetadata> metadata)
      : ContainerReader(std::move(source), ContainerFormat::Adts) {
    auto first = ReadAdtsFrame(input.Peek(7));
    start = next_ = MediaTimestamp{0, first.duration.timescale};
    first_audible_pts[0] = start;
    tracks.push_back({.id = 1, .kind = TrackKind::Audio, .timescale = next_.timescale,
                      .descriptions = {std::move(first.description)}});
    if (metadata && HasAudioMetadata(*metadata)) audio_metadata = std::move(metadata);
    if (input.Size()) IndexFrames();
  }

  std::optional<ContainerPacket> Read() override {
    const auto bytes = input.Peek(7);
    if (bytes.empty()) {
      duration = next_;
      return {};
    }
    auto header = ReadAdtsFrame(bytes);
    auto frame = Own(input.ReadBytes(header.size));
    const auto index = RegisterAudioDescription(tracks.front(), std::move(header.description));
    auto packet = MakeAdtsPacket(std::move(frame), header, 1, index, next_, next_);
    Advance(next_, header.duration);
    return packet;
  }

  std::optional<MediaPresentationRange> PresentationRange(std::size_t) const override {
    if (duration) return MediaPresentationRange{*start, *duration};
    return {};
  }

  std::optional<SeekPoint> Find(std::uint32_t id, MediaTimestamp target, SeekDirection direction, bool seek) override {
    if (index_.empty()) return ContainerReader::Find(id, target, direction, seek);
    auto anchor = std::lower_bound(index_.begin(), index_.end(), target, [](const Position& frame, MediaTimestamp time) {
      return frame.pts.Compare(time) < 0;
    });
    if (direction == SeekDirection::AtOrBefore && (anchor == index_.end() || anchor->pts != target)) {
      if (anchor == index_.begin()) return {};
      --anchor;
    }
    if (anchor == index_.end()) return {};
    auto decode = anchor;
    if (anchor != index_.begin() && std::prev(anchor)->description == anchor->description) --decode;
    if (seek) {
      input.Seek(decode->offset);
      next_ = decode->pts;
    }
    return SeekPoint{id, anchor->pts, decode == anchor ? SeekPoint::Kind::Independent : SeekPoint::Kind::NeedsPreroll,
                     anchor->offset, decode->pts};
  }

private:
  struct Position {
    std::uint64_t offset;
    MediaTimestamp pts;
    std::uint32_t description;
  };

  void Advance(MediaTimestamp& time, MediaTimestamp length) {
    const auto scale = CommonScale(time.timescale, length.timescale);
    time = {AddTime(ExactTicks(time, scale), ExactTicks(length, scale)), scale};
    tracks.front().timescale = CommonScale(*tracks.front().timescale, scale);
  }

  void IndexFrames() {
    const auto first = input.Position();
    auto time = next_;
    while (input.Position() < *input.Size()) {
      if (index_.size() == MaxContainerSamples) Fail(ContainerErrorCode::LimitExceeded, "ADTS frame index exceeds its limit");
      auto header = ReadAdtsFrame(input.Peek(7));
      const auto index = RegisterAudioDescription(tracks.front(), std::move(header.description));
      index_.push_back({input.Position(), time, index});
      input.Skip(header.size);
      Advance(time, header.duration);
    }
    duration = time;
    input.Seek(first);
  }

  MediaTimestamp next_;
  std::vector<Position> index_;
};

class AdtsWriter final : public ContainerWriter {
public:
  using ContainerWriter::ContainerWriter;

  std::optional<std::uint32_t> Write(std::uint32_t, const ContainerPacket& packet) override {
    const auto data = packet.data.AsBytes();
    const auto length = data.size() + 7;
    if (length > 8191) Fail(ContainerErrorCode::LimitExceeded, "AAC packet does not fit an ADTS frame");
    const auto& description = tracks.front().descriptions.front();
    const auto rate = *description.sample_rate;
    const MediaTimestamp time{next_, rate}, duration{1024, rate};
    if ((packet.pts && *packet.pts != time) || (packet.dts && *packet.dts != time) ||
        (packet.duration && *packet.duration != duration))
      Fail(ContainerErrorCode::Unsupported, "ADTS cannot retain timing outside its continuous AAC frame grid");
    const auto next = AddTime(next_, 1024);
    const auto config = Number<std::uint16_t>(description.initialization_data);
    const auto frequency = (config >> 7) & 15;
    const auto channels = (config >> 3) & 15;
    const std::array header{
        std::byte{0xff}, std::byte{0xf1}, static_cast<std::byte>(0x40 | (frequency << 2) | (channels >> 2)),
        static_cast<std::byte>(((channels & 3) << 6) | (length >> 11)), static_cast<std::byte>((length >> 3) & 255),
        static_cast<std::byte>(((length & 7) << 5) | 31), std::byte{0xfc}};
    output.Write(header);
    output.Write(data);
    next_ = next;
    return {};
  }

  void Finish() override {
    if (!next_) Fail(ContainerErrorCode::InvalidState, "ADTS requires at least one packet");
  }

private:
  std::int64_t next_ = 0;
};
} // namespace

void ValidateAdts(std::span<const MediaTrack> tracks) {
  if (tracks.size() != 1 || tracks[0].kind != TrackKind::Audio || tracks[0].descriptions.front().codec != CodecId::Aac ||
      tracks[0].descriptions.front().framing != PacketFraming::CodecPacket)
    Fail(ContainerErrorCode::Unsupported, "ADTS requires one raw AAC-LC track");
  const auto& track = tracks[0];
  const auto& description = track.descriptions.front();
  const auto config = ParseAac(AacLcInitialization(description.initialization_data));
  if (!config.Succeeded()) Fail(ContainerErrorCode::Unsupported, config.Error().message);
  if (description.sample_rate != config->sample_rate || description.channel_count != config->channels ||
      (track.timescale && track.timescale != description.sample_rate))
    Fail(ContainerErrorCode::InvalidArgument, "ADTS track metadata does not match AudioSpecificConfig");
  if (track.priming_samples.value_or(0) || track.padding_samples.value_or(0))
    Fail(ContainerErrorCode::Unsupported, "ADTS cannot preserve audio trim");
}

std::unique_ptr<ContainerReader> OpenAdtsReader(ContainerInput input, std::optional<MediaAudioMetadata> metadata) {
  return std::make_unique<AdtsReader>(std::move(input), std::move(metadata));
}

std::unique_ptr<ContainerWriter> OpenAdtsWriter(ContainerOutput output, std::span<const MediaTrack> tracks) {
  return std::make_unique<AdtsWriter>(std::move(output), tracks);
}

} // namespace huxerui::media::detail
