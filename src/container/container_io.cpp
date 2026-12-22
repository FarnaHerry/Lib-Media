#include "container_io.h"

#include <array>
#include <numeric>

namespace huxerui::media::detail {

[[noreturn]] void Fail(ContainerErrorCode code, std::string message) {
  throw ContainerError{code, std::move(message), {}};
}

ByteView AacLcInitialization(ByteView config) {
  // An explicit absent-SBR sync extension is equivalent to the two-byte AAC-LC description.
  if (config.size() == 5 && Number<std::uint16_t>(config, 2) == 0x56e5 && Number<std::uint8_t>(config, 4) == 0)
    return config.first(2);
  return config;
}

std::uint32_t VorbisSpeakerMask(unsigned channels) {
  constexpr std::array masks{0x4u, 0x3u, 0x7u, 0x33u, 0x37u, 0x3fu, 0x70fu, 0x63fu};
  return channels && channels <= masks.size() ? masks[channels - 1] : 0;
}

unsigned WaveToVorbisChannel(unsigned channel, unsigned channels) {
  constexpr unsigned order[8][8]{
      {0}, {0, 1}, {0, 2, 1}, {0, 1, 2, 3}, {0, 2, 1, 3, 4}, {0, 2, 1, 5, 3, 4},
      {0, 2, 1, 6, 5, 3, 4}, {0, 2, 1, 7, 5, 6, 3, 4}};
  return order[channels - 1][channel];
}

OpusHead ParseOpus(ByteView bytes, ContainerErrorCode error) {
  if (bytes.size() < 19 || Number<std::uint64_t>(bytes) != 0x4f70757348656164ull ||
      Number<std::uint8_t>(bytes, 8) != 1)
    Fail(error, "Invalid version-one OpusHead");
  const auto channels = Number<std::uint8_t>(bytes, 9);
  const auto family = Number<std::uint8_t>(bytes, 18);
  OpusHead head{channels, Number<std::uint32_t>(bytes, 12, true), Number<std::uint16_t>(bytes, 10, true), family};
  if (!family && channels >= 1 && channels <= 2 && bytes.size() == 19) {
    head.coupled = channels - 1;
    head.mapping[1] = 1;
    return head;
  }
  if (family != 1 || !channels || channels > 8 || bytes.size() != 21u + channels)
    Fail(error, "Unsupported Opus channel mapping");
  head.streams = Number<std::uint8_t>(bytes, 19);
  head.coupled = Number<std::uint8_t>(bytes, 20);
  if (!head.streams || head.coupled > head.streams || head.streams + head.coupled > 255)
    Fail(error, "Invalid Opus stream counts");
  for (unsigned channel = 0; channel < channels; ++channel) {
    const auto mapping = Number<std::uint8_t>(bytes, 21 + channel);
    if (mapping != 255 && mapping >= head.streams + head.coupled) Fail(error, "Invalid Opus stream mapping index");
    head.mapping[channel] = mapping;
  }
  return head;
}

unsigned OpusPacketSamples(ByteView packet, ContainerErrorCode error) {
  if (packet.empty()) Fail(error, "Empty Opus packet");
  const auto toc = Number<std::uint8_t>(packet);
  const auto configuration = toc >> 3;
  constexpr std::array silk{480, 960, 1920, 2880};
  constexpr std::array celt{120, 240, 480, 960};
  const auto length = configuration < 12 ? silk[configuration & 3] :
      (configuration < 16 ? silk[configuration & 1] : celt[configuration & 3]);
  unsigned frames = 1;
  if ((toc & 3) == 3) {
    if (packet.size() < 2) Fail(error, "Missing Opus frame count");
    frames = Number<std::uint8_t>(packet, 1) & 63;
  } else if (toc & 3) {
    frames = 2;
  }
  if (!frames || frames * length > 5760) Fail(error, "Opus packet duration exceeds 120 ms");
  return frames * length;
}

void AppendAlacLayout(Bytes& cookie) {
  Put(cookie, 24u);
  Put(cookie, Tag("chan"));
  Put(cookie, 0u);
  Put(cookie, AlacLayout51);
  Put(cookie, 0u);
  Put(cookie, 0u);
}

ByteView AlacCookie(ByteView cookie, ContainerErrorCode error) {
  if (cookie.size() == 24) return cookie;
  if (cookie.size() == 48 && Number<std::uint32_t>(cookie, 24) == 24 &&
      Number<std::uint32_t>(cookie, 28) == Tag("chan") && !Number<std::uint32_t>(cookie, 32)) {
    const auto channels = Number<std::uint8_t>(cookie, 9);
    const auto layout = channels == 6 ? AlacLayout51 : channels == 1 ? (100u << 16) | 1 : (101u << 16) | 2;
    if (Number<std::uint32_t>(cookie, 36) != layout)
      Fail(ContainerErrorCode::Unsupported, "Unsupported ALAC channel layout in cookie");
    return cookie.first(24);
  }
  if (cookie.size() == 48 && Number<std::uint32_t>(cookie) == 12 &&
      Number<std::uint32_t>(cookie, 4) == Tag("frma") && Number<std::uint32_t>(cookie, 8) == Tag("alac") &&
      Number<std::uint32_t>(cookie, 12) == 36 && Number<std::uint32_t>(cookie, 16) == Tag("alac") &&
      !Number<std::uint32_t>(cookie, 20))
    return cookie.last(24);
  Fail(error, "Invalid ALAC cookie");
}

AlacConfig ParseAlac(ByteView config, ContainerErrorCode error) {
  if (config.size() != 24 || Number<std::uint8_t>(config, 4) != 0)
    Fail(error, "Invalid ALACSpecificConfig");
  const auto frames = Number<std::uint32_t>(config), rate = Number<std::uint32_t>(config, 20);
  const auto channels = Number<std::uint8_t>(config, 9), bits = Number<std::uint8_t>(config, 5);
  if (!frames || !rate || (bits != 16 && bits != 20 && bits != 24 && bits != 32))
    Fail(error, "Invalid ALAC sample geometry");
  if (channels != 1 && channels != 2 && channels != 6)
    Fail(ContainerErrorCode::Unsupported, "ALAC requires mono, stereo or 5.1 back audio");
  return {frames, rate, channels, bits};
}

namespace {
class AlacBits {
public:
  AlacBits(ByteView bytes, ContainerErrorCode error) : bytes_(bytes), error_(error) {}

  std::uint32_t Read(unsigned count) {
    const auto bytes = bytes_;
    const auto offset = offset_;
    Skip(count);
    std::uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i) {
      const auto bit = offset + i;
      value = (value << 1) | ((std::to_integer<unsigned>(bytes[bit / 8]) >> (7 - bit % 8)) & 1u);
    }
    return value;
  }

  void Skip(unsigned count) {
    const auto end = offset_ + count;
    const auto bytes = end / 8;
    if (bytes > bytes_.size() || (bytes == bytes_.size() && end % 8))
      Fail(error_, "Truncated ALAC packet header");
    bytes_ = bytes_.subspan(bytes);
    offset_ = end % 8;
  }

  void Align() { Skip((8 - offset_) % 8); }

private:
  ByteView bytes_;
  ContainerErrorCode error_;
  unsigned offset_ = 0;
};

} // namespace

unsigned AlacPacketSamples(ByteView bytes, const AlacConfig& config, ContainerErrorCode error) {
  constexpr unsigned data_stream = 4, fill = 6;
  AlacBits bits(bytes, error);
  auto element = bits.Read(3);
  while (element == data_stream || element == fill) {
    unsigned length;
    if (element == data_stream) {
      bits.Skip(4); // Element instance tag.
      const bool align = bits.Read(1) != 0;
      length = bits.Read(8);
      if (length == 255) length += bits.Read(8);
      if (align) bits.Align();
    } else {
      length = bits.Read(4);
      if (length == 15) length = 14 + bits.Read(8);
    }
    bits.Skip(length * 8);
    element = bits.Read(3);
  }
  if (element != (config.channels == 2 ? 1u : 0u))
    Fail(error, "Invalid ALAC packet header");
  bits.Skip(4); // Element instance tag.
  const auto reserved = bits.Read(12);
  const bool partial = bits.Read(1) != 0;
  const auto shifted = bits.Read(2);
  bits.Skip(1); // Uncompressed flag.
  if (reserved || shifted == 3)
    Fail(error, "Invalid ALAC packet header");
  const auto samples = partial ? bits.Read(32) : config.frame_length;
  if (!samples || samples > config.frame_length)
    Fail(error, "ALAC packet exceeds the configured frame length");
  return samples;
}

std::uint64_t AddOffset(std::uint64_t offset, std::uint64_t size) {
  if (size > std::numeric_limits<std::uint64_t>::max() - offset)
    Fail(ContainerErrorCode::InvalidData, "Container offset overflows");
  return offset + size;
}

std::int64_t AddTime(std::int64_t time, std::int64_t delta) {
  if ((delta > 0 && time > std::numeric_limits<std::int64_t>::max() - delta) ||
      (delta < 0 && time < std::numeric_limits<std::int64_t>::min() - delta))
    Fail(ContainerErrorCode::LimitExceeded, "Container time overflows");
  return time + delta;
}

std::int64_t SubTime(std::int64_t time, std::int64_t start) {
  if ((start > 0 && time < std::numeric_limits<std::int64_t>::min() + start) ||
      (start < 0 && time > std::numeric_limits<std::int64_t>::max() + start))
    Fail(ContainerErrorCode::LimitExceeded, "Container time overflows");
  return time - start;
}

std::uint32_t CommonScale(std::uint32_t first, std::uint32_t second) {
  if (!first || !second) Fail(ContainerErrorCode::InvalidData, "Zero container timescale");
  auto scale = static_cast<std::uint64_t>(first / std::gcd(first, second)) * second;
  if (scale > std::numeric_limits<std::uint32_t>::max())
    Fail(ContainerErrorCode::Unsupported, "Container clocks have no representable exact common scale");
  return static_cast<std::uint32_t>(scale);
}

std::int64_t ExactTicks(MediaTimestamp time, std::uint32_t scale) {
  auto scaled = time.Rescale(scale);
  if (!scaled || scaled->Compare(time) != 0)
    Fail(ContainerErrorCode::InvalidArgument, "Timestamp is outside the track's exact tick grid");
  return scaled->ticks;
}

std::uint32_t PacketTrack(std::span<const MediaTrack> tracks, std::uint32_t id) {
  auto track = std::ranges::find(tracks, id, &MediaTrack::id);
  if (track == tracks.end()) Fail(ContainerErrorCode::InvalidArgument, "Unknown container track ID");
  return static_cast<std::uint32_t>(track - tracks.begin());
}

ContainerInput::ContainerInput(RandomAccessStream input) : stream_(std::move(input)) {
  size_ = UnwrapIo(std::get<RandomAccessStream>(stream_).Size());
}

void ContainerInput::RefreshSize() {
  const auto size = UnwrapIo(std::get<RandomAccessStream>(stream_).Size());
  if (!size || (size_ && *size < *size_))
    Fail(ContainerErrorCode::InvalidData, "Growing input lost its size or was truncated");
  size_ = size;
}

std::size_t ContainerInput::Pull(std::uint64_t offset, std::span<std::byte> bytes) {
  if (auto* input = std::get_if<RandomAccessStream>(&stream_)) return UnwrapIo(input->ReadAt(offset, bytes));
  return UnwrapIo(std::get<InputStream>(stream_).Read(bytes));
}

ByteView ContainerInput::Peek(std::size_t count) {
  // Replay probe bytes on both kinds of stream so format selection never consumes input.
  const auto previous = prefix_.size();
  if (previous >= count) return ByteView(prefix_).first(count);
  prefix_.resize(count);
  auto filled = previous;
  while (filled < count) {
    auto size = Pull(AddOffset(position_, filled), std::span(prefix_).subspan(filled));
    if (!size) break;
    filled += size;
  }
  prefix_.resize(filled);
  return prefix_;
}

bool ContainerInput::ReadExact(std::span<std::byte> bytes) {
  auto filled = std::min(prefix_.size(), bytes.size());
  std::copy_n(prefix_.begin(), filled, bytes.begin());
  prefix_.erase(prefix_.begin(), prefix_.begin() + filled);
  position_ = AddOffset(position_, filled);
  while (filled < bytes.size()) {
    const auto count = Pull(position_, bytes.subspan(filled));
    if (!count) {
      if (!filled) return false;
      Fail(ContainerErrorCode::InvalidData, "Truncated container data");
    }
    position_ = AddOffset(position_, count);
    filled += count;
  }
  return true;
}

Bytes ContainerInput::ReadBytes(std::size_t count) {
  Bytes bytes(count);
  if (!ReadExact(bytes)) Fail(ContainerErrorCode::InvalidData, "Unexpected end of container");
  return bytes;
}

void ContainerInput::Skip(std::uint64_t count) {
  if (Random() && size_) {
    Seek(AddOffset(position_, count));
    return;
  }
  std::array<std::byte, 4096> scratch;
  while (count) {
    auto step = static_cast<std::size_t>(std::min<std::uint64_t>(scratch.size(), count));
    if (!ReadExact(std::span(scratch).first(step))) Fail(ContainerErrorCode::InvalidData, "Truncated container chunk");
    count -= step;
  }
}

void ContainerInput::Seek(std::uint64_t offset) {
  if (!Random()) Fail(ContainerErrorCode::NeedRandomAccess, "Container input cannot seek");
  if (size_ && offset > *size_) Fail(ContainerErrorCode::InvalidData, "Container offset exceeds file size");
  prefix_.clear();
  position_ = offset;
}

void ContainerInput::Close() {
  if (auto* input = std::get_if<RandomAccessStream>(&stream_)) UnwrapIo(input->Close());
}

ContainerOutput::ContainerOutput(RandomAccessStream output) : stream_(std::move(output)) {
  auto& file = std::get<RandomAccessStream>(stream_);
  if (UnwrapIo(file.Size()) != 0) Fail(ContainerErrorCode::InvalidArgument, "Random-access output must be empty");
  UnwrapIo(file.WriteAt(0, {}));
}

void ContainerOutput::Write(ByteView bytes) {
  const auto end = AddOffset(position_, bytes.size());
  if (auto* output = std::get_if<RandomAccessStream>(&stream_)) {
    UnwrapIo(output->WriteAt(position_, bytes));
  } else {
    UnwrapIo(std::get<OutputStream>(stream_).Write(bytes));
  }
  position_ = end;
}

void ContainerOutput::Patch(std::uint64_t offset, ByteView bytes) {
  if (!Random()) Fail(ContainerErrorCode::NeedRandomAccess, "Container output cannot backpatch");
  UnwrapIo(std::get<RandomAccessStream>(stream_).WriteAt(offset, bytes));
}

void ContainerOutput::RequireReadable() {
  std::array<std::byte, 1> probe;
  try {
    UnwrapIo(std::get<RandomAccessStream>(stream_).ReadAt(0, probe));
  } catch (const std::logic_error&) {
    Fail(ContainerErrorCode::InvalidArgument, "Fast-start output requires a read/write stream");
  }
}

void ContainerOutput::Insert(std::uint64_t offset, ByteView bytes) {
  auto& stream = std::get<RandomAccessStream>(stream_);
  const auto end = AddOffset(position_, bytes.size());
  std::array<std::byte, 64 * 1024> buffer;
  auto remaining = position_ - offset;
  // Move the tail backwards so an overlapping write cannot overwrite unread bytes.
  while (remaining) {
    auto chunk = std::span(buffer).first(std::min<std::uint64_t>(buffer.size(), remaining));
    remaining -= chunk.size();
    const auto source = offset + remaining;
    for (std::size_t read = 0; read < chunk.size();) {
      const auto count = UnwrapIo(stream.ReadAt(source + read, chunk.subspan(read)));
      if (!count) Fail(ContainerErrorCode::InvalidData, "Container output ended during relocation");
      read += count;
    }
    Patch(source + bytes.size(), chunk);
  }
  Patch(offset, bytes);
  position_ = end;
}

void ContainerOutput::Close() {
  std::visit([](auto& output) { UnwrapIo(output.Close()); }, stream_);
}

std::optional<SeekPoint> ContainerReader::Find(std::uint32_t, MediaTimestamp, SeekDirection, bool seek) {
  if (seek && !input.Random()) Fail(ContainerErrorCode::NeedRandomAccess, "Container input cannot seek");
  Fail(ContainerErrorCode::IndexUnavailable, "This layout has no covered seek index");
}

MatroskaMetadata ContainerReader::ReadMatroskaMetadata() {
  Fail(ContainerErrorCode::Unsupported, "Matroska metadata requires a Matroska input");
}

std::uint32_t ContainerReader::RegisterAudioDescription(MediaTrack& track, MediaSampleDescription description) {
  auto& descriptions = track.descriptions;
  const auto existing = std::ranges::find_if(descriptions, [&](const MediaSampleDescription& other) {
    return other.initialization_data == description.initialization_data && other.sample_rate == description.sample_rate &&
           other.channel_count == description.channel_count;
  });
  if (existing != descriptions.end()) return static_cast<std::uint32_t>(existing - descriptions.begin()) + 1;
  descriptions.push_back(std::move(description));
  return static_cast<std::uint32_t>(descriptions.size());
}

} // namespace huxerui::media::detail

namespace huxerui::media {

ContainerResult<void> MapToPresentation(std::span<const MediaTrack::Edit> edits, MediaTimestamp media_begin,
                                        MediaTimestamp media_end, std::vector<MediaPresentationSlice>& output) {
  using namespace detail;
  constexpr auto invalid = ContainerErrorCode::InvalidArgument;
  output.clear();
  auto result = ContainerCall<void>([&] {
    if (!media_begin.timescale || !media_end.timescale || media_begin.Compare(media_end) > 0)
      Fail(invalid, "Invalid media interval");
    if (media_begin == media_end) return;
    if (edits.empty()) {
      output.push_back({media_begin, {media_begin, media_end}});
      return;
    }
    const auto reduced_scale = [](MediaTimestamp time) -> std::uint32_t {
      if (!time.timescale) Fail(ContainerErrorCode::InvalidArgument, "Zero presentation edit timescale");
      const auto remainder = time.ticks % time.timescale;
      return time.timescale / std::gcd<std::int64_t>(time.timescale, remainder);
    };
    auto scale = CommonScale(reduced_scale(media_begin), reduced_scale(media_end));
    for (const auto& edit : edits) {
      scale = CommonScale(scale, reduced_scale(edit.duration));
      if (edit.media_start) scale = CommonScale(scale, reduced_scale(*edit.media_start));
    }
    const auto first = ExactTicks(media_begin, scale), last = ExactTicks(media_end, scale);
    VisitEdits(edits, scale, invalid, [&](auto begin, auto, auto media, auto media_end) {
      const auto low = std::max(first, media), high = std::min(last, media_end);
      if (high > low) output.push_back({{low, scale},
          {{AddTime(begin, low - media), scale}, {AddTime(begin, high - media), scale}}});
    });
  });
  if (!result.Succeeded()) output.clear();
  return result;
}

} // namespace huxerui::media
