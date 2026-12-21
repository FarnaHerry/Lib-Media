#include "annex_b.h"
#include "audio_import.h"
#include "codec/common.h"

#include <map>

namespace huxerui::media::detail {
namespace {

constexpr auto Invalid = ContainerErrorCode::InvalidData;
constexpr auto Unsupported = ContainerErrorCode::Unsupported;
constexpr unsigned PacketBytes = 188;
constexpr std::uint32_t Clock = 90000;
constexpr std::int64_t ClockWrap = std::int64_t{1} << 33;

unsigned Octet(ByteView bytes, std::size_t offset) { return Number<std::uint8_t>(bytes, offset); }

std::uint32_t Crc(ByteView bytes) {
  auto value = UINT32_MAX;
  for (auto byte : bytes) {
    value ^= std::uint32_t(std::to_integer<unsigned>(byte)) << 24;
    for (unsigned bit = 0; bit < 8; ++bit)
      value = (value << 1) ^ ((value & 0x80000000u) ? 0x04c11db7u : 0);
  }
  return value;
}

class Section {
public:
  template<class Visit> void Push(ByteView bytes, bool start, Visit visit) {
    if (start) {
      const auto pointer = Octet(bytes, 0);
      const auto prefix = Slice(bytes, 1, pointer);
      if (!buffer_.empty()) {
        AppendPayload(prefix, visit);
        if (!buffer_.empty()) Fail(Invalid, "Incomplete MPEG-TS table section");
      }
      bytes = bytes.subspan(1 + pointer);
    } else if (buffer_.empty()) return;
    AppendPayload(bytes, visit);
  }

private:
  template<class Visit> void AppendPayload(ByteView bytes, Visit visit) {
    while (!bytes.empty()) {
      if (buffer_.empty() && bytes.front() == std::byte{255}) return;
      std::size_t target = 3;
      if (buffer_.size() >= target) {
        target += Number<std::uint16_t>(buffer_, 1) & 0xfff;
        if (target < 8 || target > 1024) Fail(Invalid, "Invalid MPEG-TS table size");
      }
      const auto count = std::min(target - buffer_.size(), bytes.size());
      Append(buffer_, bytes.first(count));
      bytes = bytes.subspan(count);
      if (target == 3 || buffer_.size() != target) continue;
      if (Crc(buffer_)) Fail(Invalid, "MPEG-TS table CRC differs");
      visit(ByteView(buffer_).first(buffer_.size() - 4));
      buffer_.clear();
    }
  }

  Bytes buffer_;
};

std::int64_t ReadTime(ByteView bytes, unsigned prefix) {
  const auto a = Octet(bytes, 0);
  const auto b = Number<std::uint16_t>(bytes, 1);
  const auto c = Number<std::uint16_t>(bytes, 3);
  if (a >> 4 != prefix || !(a & b & c & 1)) Fail(Invalid, "Invalid MPEG-TS PES timestamp markers");
  return (std::int64_t((a >> 1) & 7) << 30) | (std::int64_t(b >> 1) << 15) | (c >> 1);
}

std::int64_t Unwrap(std::int64_t value, std::optional<std::int64_t> previous) {
  if (!previous) return value;
  value += (*previous / ClockWrap) * ClockWrap;
  if (value - *previous > ClockWrap / 2) value -= ClockWrap;
  if (*previous - value > ClockWrap / 2) value += ClockWrap;
  return value;
}

CodecId ProgramCodec(unsigned type, ByteView descriptors) {
  switch (type) {
    case 0x1b: return CodecId::H264;
    case 0x24: return CodecId::Hevc;
    case 0x0f: return CodecId::Aac;
    case 0x81: return CodecId::Ac3;
    case 0x87: return CodecId::Eac3;
    case 0x82: return CodecId::Dts;
    default: break;
  }
  if (type != 0x06) return CodecId::Unknown;
  while (!descriptors.empty()) {
    const auto tag = Octet(descriptors, 0);
    const auto data = Slice(descriptors, 2, Octet(descriptors, 1));
    if (tag == 0x6a) return CodecId::Ac3;
    if (tag == 0x7a) return CodecId::Eac3;
    if (tag == 0x7b) return CodecId::Dts;
    if (tag == 5 && data.size() >= 4) {
      switch (Number<std::uint32_t>(data)) {
        case Tag("AC-3"): return CodecId::Ac3;
        case Tag("EAC3"): return CodecId::Eac3;
        case Tag("DTS1"): case Tag("DTS2"): case Tag("DTS3"): return CodecId::Dts;
        default: break;
      }
    }
    descriptors = descriptors.subspan(2 + data.size());
  }
  return CodecId::Unknown;
}

struct Pes {
  ByteView data;
  std::optional<std::int64_t> pts, dts;
};

Pes ParsePes(ByteView bytes, std::optional<std::int64_t> previous) {
  if (bytes.size() < 9 || (Number<std::uint32_t>(bytes) >> 8) != 1 || (Octet(bytes, 6) & 0xc0) != 0x80)
    Fail(Invalid, "Invalid MPEG-TS PES header");
  const auto length = Number<std::uint16_t>(bytes, 4);
  if (length) bytes = Slice(bytes, 0, std::size_t(length) + 6);
  const auto header = Slice(bytes, 9, Octet(bytes, 8));
  const auto mode = Octet(bytes, 7) >> 6;
  if (!mode) return {bytes.subspan(9 + header.size()), {}, {}};
  if (mode == 1) Fail(Invalid, "Invalid MPEG-TS PES timestamp flags");
  const auto dts = Unwrap(mode == 3 ? ReadTime(Slice(header, 5, 5), 1) : ReadTime(header, 2), previous);
  const auto pts = mode == 3 ? Unwrap(ReadTime(header, 3), dts) : dts;
  return {bytes.subspan(9 + header.size()), pts, dts};
}

class TransportReader final : public IndexedImport {
public:
  explicit TransportReader(ContainerInput source) : IndexedImport(std::move(source), ContainerFormat::MpegTs) {
    const auto bytes = ReadImportBytes(input);
    if (bytes.size() % PacketBytes) Fail(Invalid, "MPEG-TS input ends inside a packet");
    for (std::size_t offset = 0; offset < bytes.size(); offset += PacketBytes)
      ParsePacket(ByteView(bytes).subspan(offset, PacketBytes), offset);
    for (auto& [pid, stream] : streams_) {
      Flush(stream);
      if (!stream.partial.empty()) Fail(Invalid, "MPEG-TS ends inside an audio frame");
      FlushDolby(stream);
      if (stream.pending_video) {
        stream.pending_video->packet.duration = stream.last_delta;
        Queue(std::move(*stream.pending_video));
      }
      if (stream.video && !stream.video->Descriptions().empty())
        tracks.push_back({.id = stream.id, .kind = TrackKind::Video, .timescale = Clock,
            .descriptions = stream.video->Descriptions()});
      if (!stream.rejected && !stream.audio.descriptions.empty())
        tracks.push_back(std::move(stream.audio));
    }
    if (tracks.empty()) Fail(Unsupported, "MPEG-TS program has no supported audio or video streams");
    if (packets_.empty()) Fail(Invalid, "MPEG-TS program has no supported packets");
    const auto earliest = std::ranges::min_element(packets_, [](const auto& a, const auto& b) {
      return a.packet.pts->Compare(*b.packet.pts) < 0;
    });
    const MediaTimestamp origin{ExactTicks(*earliest->packet.pts, Clock), Clock};
    std::ranges::stable_sort(packets_, [](const auto& a, const auto& b) { return a.packet.dts->Compare(*b.packet.dts) < 0; });
    for (auto& item : std::exchange(packets_, {})) {
      for (auto* time : {&*item.packet.pts, &*item.packet.dts})
        time->ticks = SubTime(time->ticks, ExactTicks(origin, time->timescale));
      Add(std::move(item.packet), item.offset);
    }
    Complete();
  }

private:
  struct IndexedPacket {
    ContainerPacket packet;
    std::uint64_t offset;
  };
  struct Stream {
    Stream(std::uint32_t id, CodecId codec) : id(id), codec(codec) {
      if (codec == CodecId::H264 || codec == CodecId::Hevc) video.emplace(codec);
      else audio = {.id = id, .kind = TrackKind::Audio, .timescale = Clock};
    }
    std::uint32_t id;
    CodecId codec;
    std::optional<AnnexBTrack> video;
    MediaTrack audio;
    MediaTimestamp audio_pts{0, 0}, audio_dts{0, 0};
    Bytes partial;
    std::uint64_t partial_offset = 0;
    std::optional<IndexedPacket> pending_dolby;
    Bytes dolby;
    bool rejected = false;
    std::optional<std::int64_t> last_dts;
    std::optional<IndexedPacket> pending_video;
    std::optional<MediaTimestamp> last_delta;
    Bytes bytes;
    std::uint64_t offset = 0;
  };

  void Queue(IndexedPacket item) {
    if (packets_.size() == MaxContainerSamples) Fail(ContainerErrorCode::LimitExceeded, "MPEG-TS packet index exceeds its limit");
    packets_.push_back(std::move(item));
  }

  void ReadPat(ByteView table) {
    if (Octet(table, 0) != 0 || table.size() < 8 || (table.size() - 8) % 4)
      Fail(Invalid, "Invalid MPEG-TS program association table");
    if (!(Octet(table, 5) & 1)) return;
    if (Octet(table, 6) || Octet(table, 7)) Fail(Unsupported, "Multi-section MPEG-TS program tables are unsupported");
    std::optional<unsigned> pid;
    unsigned program = 0;
    for (std::size_t i = 8; i < table.size(); i += 4) {
      const auto number = Number<std::uint16_t>(table, i);
      if (!number) continue;
      if (pid) Fail(Unsupported, "MPEG-TS import requires a single program");
      pid = Number<std::uint16_t>(table, i + 2) & 0x1fff;
      program = number;
    }
    if (!pid || (pmt_pid_ && (*pmt_pid_ != *pid || program_ != program)))
      Fail(Unsupported, "MPEG-TS program changed");
    pmt_pid_ = pid;
    program_ = program;
  }

  void ReadPmt(ByteView table) {
    if (Octet(table, 0) != 2 || table.size() < 12 || Number<std::uint16_t>(table, 3) != program_)
      Fail(Invalid, "Invalid MPEG-TS program map");
    if (!(Octet(table, 5) & 1)) return;
    if (Octet(table, 6) || Octet(table, 7)) Fail(Unsupported, "Multi-section MPEG-TS program maps are unsupported");
    if (!map_.empty()) {
      if (!std::ranges::equal(map_, table)) Fail(Unsupported, "MPEG-TS program map changed");
      return;
    }
    map_.assign(table.begin(), table.end());
    const auto descriptors = Number<std::uint16_t>(table, 10) & 0xfff;
    auto entries = Slice(table, 12, table.size() - 12);
    entries = entries.subspan(Slice(entries, 0, descriptors).size());
    while (!entries.empty()) {
      const auto type = Octet(entries, 0);
      const auto pid = Number<std::uint16_t>(entries, 1) & 0x1fff;
      const auto size = Number<std::uint16_t>(entries, 3) & 0xfff;
      const auto codec = ProgramCodec(type, Slice(entries, 5, size));
      entries = entries.subspan(5 + size);
      if (codec == CodecId::Unknown) continue;
      if (streams_.size() == MaxContainerTracks)
        Fail(ContainerErrorCode::LimitExceeded, "MPEG-TS program has too many supported streams");
      if (!streams_.try_emplace(pid, static_cast<std::uint32_t>(streams_.size() + 1), codec).second)
        Fail(Invalid, "Duplicate MPEG-TS stream PID");
    }
  }

  void ParsePacket(ByteView packet, std::uint64_t offset) {
    if (Octet(packet, 0) != 0x47 || (Octet(packet, 1) & 128))
      Fail(Invalid, "Invalid MPEG-TS packet sync or transport error");
    const bool start = Octet(packet, 1) & 64;
    const auto pid = Number<std::uint16_t>(packet, 1) & 0x1fff;
    const auto control = Octet(packet, 3);
    const auto stream = streams_.find(pid);
    if (pid && pid != pmt_pid_ && stream == streams_.end()) return;
    if (stream != streams_.end() && stream->second.rejected) return;
    if ((control & 0xc0) || !(control & 0x30)) Fail(Unsupported, "MPEG-TS packet is scrambled or has invalid adaptation");
    std::size_t data = 4;
    if (control & 0x20) {
      const auto length = Octet(packet, 4);
      Slice(packet, 5, length);
      if (length && (Octet(packet, 5) & 128))
        Fail(Unsupported, "MPEG-TS import requires a continuous program");
      data = 5 + length;
    }
    if (!(control & 0x10) || data >= PacketBytes) return;
    const auto counter = control & 15;
    const auto [entry, fresh] = continuity_.try_emplace(pid, counter);
    if (!fresh && counter != ((entry->second + 1) & 15)) Fail(Invalid, "MPEG-TS continuity counter differs");
    entry->second = counter;
    const auto payload = packet.subspan(data);
    if (!pid) pat_.Push(payload, start, [&](ByteView section) { ReadPat(section); });
    else if (pid == pmt_pid_) pmt_.Push(payload, start, [&](ByteView section) { ReadPmt(section); });
    else {
      auto& state = stream->second;
      if (start) {
        Flush(state);
        if (state.rejected) return;
        state.offset = offset;
      } else if (state.bytes.empty()) return;
      if (payload.size() > MaxContainerPacket - state.bytes.size())
        Fail(ContainerErrorCode::LimitExceeded, "MPEG-TS PES exceeds its byte limit");
      Append(state.bytes, payload);
    }
  }

  void Flush(Stream& stream) {
    if (stream.bytes.empty()) return;
    const auto pes = ParsePes(stream.bytes, stream.last_dts ? stream.last_dts : clock_);
    if (pes.dts) {
      if (stream.video && stream.last_dts && *pes.dts <= *stream.last_dts)
        Fail(Unsupported, "MPEG-TS video decode timestamps must increase");
      stream.last_dts = clock_ = pes.dts;
    }
    if (stream.video) {
      if (!pes.pts) Fail(Unsupported, "MPEG-TS video PES requires presentation timestamps");
      const auto nals = SplitAnnexB(pes.data);
      if (auto packet = stream.video->Convert(nals, stream.id)) {
        packet->pts = MediaTimestamp{*pes.pts, Clock};
        packet->dts = MediaTimestamp{*pes.dts, Clock};
        if (stream.pending_video) {
          stream.last_delta = MediaTimestamp{SubTime(*pes.dts, stream.pending_video->packet.dts->ticks), Clock};
          stream.pending_video->packet.duration = stream.last_delta;
          Queue(std::move(*stream.pending_video));
        }
        stream.pending_video = IndexedPacket{std::move(*packet), stream.offset};
      }
    } else {
      try {
        ReadAudio(stream, pes);
      } catch (const ContainerError& error) {
        if (error.code != Unsupported) throw;
        stream.rejected = true;
        stream.partial.clear();
        stream.pending_dolby.reset();
        stream.dolby.clear();
        std::erase_if(packets_, [&](const IndexedPacket& item) { return item.packet.track_id == stream.id; });
      }
    }
    stream.bytes.clear();
  }

  void FlushDolby(Stream& stream) {
    if (!stream.pending_dolby) return;
    auto item = *std::exchange(stream.pending_dolby, {});
    item.packet.data = Own(std::exchange(stream.dolby, {}));
    Queue(std::move(item));
  }

  void ReadAudio(Stream& stream, const Pes& pes) {
    const auto carried = stream.partial.size();
    auto offset = stream.offset;
    auto data = pes.data;
    Bytes joined;
    if (carried) {
      joined = std::exchange(stream.partial, {});
      Append(joined, data);
      data = joined;
      offset = stream.partial_offset;
    }
    const auto bytes = data.size();
    bool anchored = false;
    while (!data.empty()) {
      const bool new_frame = bytes - data.size() >= carried;
      if (new_frame) offset = stream.offset;
      if (data.size() < (stream.codec == CodecId::Dts ? 12u : 7u)) {
        if (new_frame && !anchored) AnchorAudio(stream, pes);
        break;
      }
      std::optional<AdtsFrame> adts;
      AudioSyncFrame frame;
      if (stream.codec == CodecId::Aac) {
        adts = ReadAdtsFrame(data);
        frame = {adts->duration, adts->size, adts->description.channel_count.value_or(0)};
      } else {
        frame = ReadAudioSyncFrame(stream.codec, data);
      }
      if (new_frame && !anchored && !frame.dependent) {
        AnchorAudio(stream, pes);
        anchored = true;
      }
      if (frame.size > data.size()) break;
      const auto raw = data.first(frame.size);
      data = data.subspan(frame.size);
      if (frame.dependent) {
        if (!stream.pending_dolby || stream.pending_dolby->packet.duration != frame.duration)
          Fail(Unsupported, "MPEG-TS E-AC-3 dependent frame has no matching independent frame");
        if (raw.size() > MaxContainerPacket - stream.dolby.size())
          Fail(ContainerErrorCode::LimitExceeded, "MPEG-TS E-AC-3 access unit exceeds its byte limit");
        Append(stream.dolby, raw);
        continue;
      }
      auto description = adts ? std::move(adts->description) :
          MediaSampleDescription{.codec = stream.codec, .sample_rate = frame.duration.timescale};
      if (frame.channels) description.channel_count = frame.channels;
      const auto index = RegisterAudioDescription(stream.audio, std::move(description));
      const auto scale = CommonScale(stream.audio_pts.timescale, CommonScale(frame.duration.timescale, Clock));
      stream.audio.timescale = CommonScale(*stream.audio.timescale, scale);
      const auto pts = MediaTimestamp{ExactTicks(stream.audio_pts, scale), scale};
      const auto dts = MediaTimestamp{ExactTicks(stream.audio_dts, scale), scale};
      if (adts) {
        Queue({MakeAdtsPacket(Own(Bytes(raw.begin(), raw.end())), *adts, stream.id, index, pts, dts), offset});
      } else {
        ContainerPacket packet{stream.id, {}, pts, dts, frame.duration, true, {}, index};
        if (stream.codec == CodecId::Eac3) {
          FlushDolby(stream);
          stream.dolby.assign(raw.begin(), raw.end());
          stream.pending_dolby = IndexedPacket{std::move(packet), offset};
        } else {
          packet.data = Own(Bytes(raw.begin(), raw.end()));
          Queue({std::move(packet), offset});
        }
      }
      const auto delta = ExactTicks(frame.duration, scale);
      stream.audio_pts = {AddTime(pts.ticks, delta), scale};
      stream.audio_dts = {AddTime(dts.ticks, delta), scale};
    }
    if (!data.empty()) {
      stream.partial.assign(data.begin(), data.end());
      stream.partial_offset = offset;
    }
  }

  void AnchorAudio(Stream& stream, const Pes& pes) {
    if (!pes.pts) {
      if (!stream.audio_pts.timescale) Fail(Unsupported, "MPEG-TS audio requires an initial presentation timestamp");
      return;
    }
    if (stream.audio_pts.timescale) {
      const auto scale = stream.audio_pts.timescale;
      const auto pts = ExactTicks({*pes.pts, Clock}, scale);
      const auto dts = ExactTicks({*pes.dts, Clock}, scale);
      const auto tolerance = std::int64_t(scale / Clock);
      const auto pts_delta = SubTime(pts, stream.audio_pts.ticks);
      const auto dts_delta = SubTime(dts, stream.audio_dts.ticks);
      if (pts_delta >= -tolerance && pts_delta <= tolerance && dts_delta >= -tolerance && dts_delta <= tolerance) return;
    }
    stream.audio_pts = {*pes.pts, Clock};
    stream.audio_dts = {*pes.dts, Clock};
  }

  Section pat_, pmt_;
  std::optional<int> pmt_pid_;
  unsigned program_ = 0;
  std::map<int, int> continuity_;
  std::map<int, Stream> streams_;
  std::vector<IndexedPacket> packets_;
  std::optional<std::int64_t> clock_;
  Bytes map_;
};

} // namespace

bool LooksLikeMpegTs(ByteView prefix) {
  return prefix.size() > 2 * PacketBytes && prefix[0] == std::byte{0x47} &&
      prefix[PacketBytes] == std::byte{0x47} && prefix[2 * PacketBytes] == std::byte{0x47};
}

std::unique_ptr<ContainerReader> OpenMpegTsReader(ContainerInput input) {
  return std::make_unique<TransportReader>(std::move(input));
}

} // namespace huxerui::media::detail
