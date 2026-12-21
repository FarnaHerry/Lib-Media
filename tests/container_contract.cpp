#include <huxerui/file.h>
#include <huxerui/media_container.h>

#include "container/ebml.h"
#include "container/mp4.h"
#include "format/packed_pcm.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace huxerui;
using namespace huxerui::media;
namespace fs = std::filesystem;

namespace {
void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

template<class T, class E> T Take(Result<T, E> result) {
  if (!result.Succeeded()) throw std::runtime_error(result.Error().message);
  return std::move(result).Value();
}

File Path(const fs::path& path) { return File(path.u8string()); }

RandomAccessStream Output(const fs::path& path) {
  return Take(Path(path).OpenRandomAccess(FileAccessMode::WriteOnly, FileOpenMode::CreateNew));
}

BufferReference BytesRef(Bytes bytes) {
  auto owner = std::make_shared<Bytes>(std::move(bytes));
  return BufferReference(*owner, owner);
}

std::optional<ContainerPacket> ReadPacket(MediaDemuxer& reader) {
  while (auto item = Take(reader.Read())) {
    if (auto* packet = std::get_if<ContainerPacket>(&*item)) return std::move(*packet);
  }
  return {};
}

struct TrackFixture {
  MediaTrack track;
  std::vector<ContainerPacket> packets;
};

TrackFixture Fixture(bool audio, bool fragmented) {
  const auto base = fs::path(MEDIA_FIXTURES) / "codec";
  const std::string name = audio ? "aac" : "avc";
  TrackFixture fixture;
  auto& track = fixture.track;
  track.descriptions.resize(1);
  track.id = audio ? 2 : 1;
  track.kind = audio ? TrackKind::Audio : TrackKind::Video;
  track.descriptions.front().codec = audio ? CodecId::Aac : CodecId::H264;
  track.descriptions.front().framing = audio ? PacketFraming::CodecPacket : PacketFraming::LengthPrefixedNals;
  track.descriptions.front().initialization_data = Take(Path(base / (name + ".config")).ReadBytes());
  if (audio) {
    track.descriptions.front().sample_rate = 48000;
    track.descriptions.front().channel_count = 2;
  } else {
    track.descriptions.front().coded_width = 64;
    track.descriptions.front().coded_height = 48;
    track.descriptions.front().visible = VideoRectangle{2, 2, 60, 44};
  }
  std::ifstream rows(base / (name + ".txt"));
  std::string file;
  std::int64_t pts, dts, duration;
  std::uint32_t scale;
  int sync;
  while (rows >> file >> pts >> dts >> duration >> scale >> sync) {
    track.timescale = scale;
    const auto shift = fragmented ? scale : 0;
    fixture.packets.push_back({track.id, BytesRef(Take(Path(base / file).ReadBytes())),
                              MediaTimestamp{pts + shift, scale}, MediaTimestamp{dts + shift, scale},
                              MediaTimestamp{duration, scale}, sync != 0});
  }
  Check(!fixture.packets.empty(), "Missing codec fixtures");
  if (audio && !fragmented) fixture.packets.back().duration = MediaTimestamp{1024, 48000};
  if (fragmented && !audio) {
    const auto count = fixture.packets.size();
    const auto span = fixture.packets.back().dts->ticks + fixture.packets.back().duration->ticks -
                      fixture.packets.front().dts->ticks;
    for (std::size_t i = 0; i < count; ++i) {
      auto packet = fixture.packets[i];
      packet.pts->ticks += span;
      packet.dts->ticks += span;
      fixture.packets.push_back(std::move(packet));
    }
  }
  return fixture;
}

void Compare(const ContainerPacket& actual, const ContainerPacket& expected) {
  Check(actual.track_id == expected.track_id && actual.pts == expected.pts && actual.dts == expected.dts &&
        actual.duration == expected.duration && actual.sync_sample == expected.sync_sample &&
        actual.sample_description_index == expected.sample_description_index &&
        std::ranges::equal(actual.data.AsBytes(), expected.data.AsBytes()), "Container packet differs after round trip");
}

void Mp4(const fs::path& path, ContainerLayout layout) {
  const bool fragmented = layout == ContainerLayout::Fragmented;
  const bool fast_start = layout == ContainerLayout::FastStart;
  const auto video = Fixture(false, fragmented);
  const auto audio = Fixture(true, fragmented);
  const std::array tracks{video.track, audio.track};
  using Requirement = MediaMuxer::OutputRequirement;
  const auto requirement = Take(MediaMuxer::ValidateOutput(ContainerFormat::Mp4, tracks, {.layout = layout}));
  Check(requirement == (fragmented ? Requirement::SequentialWrite :
                       fast_start ? Requirement::RandomReadWrite : Requirement::RandomWrite),
        "Wrong MP4 output requirement");
  const auto file = Path(path);
  if (fast_start) {
    auto write_only = Output(path);
    auto rejected = MediaMuxer::Open(std::move(write_only), ContainerFormat::Mp4, tracks, {.layout = layout});
    Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::InvalidArgument &&
          fs::file_size(path) == 0, "Fast-start accepted a write-only destination");
  }
  auto mux = fragmented
      ? Take(MediaMuxer::Open(Take(file.OpenWrite()), ContainerFormat::Mp4, tracks, {.layout = layout}))
      : Take(MediaMuxer::Open(fast_start ? Take(file.OpenRandomAccess(FileAccessMode::ReadWrite)) : Output(path),
                             ContainerFormat::Mp4, tracks, {.layout = layout}));

  auto untimed = video.packets[0];
  untimed.dts.reset();
  auto error = mux.TryWrite(untimed);
  Check(!error.Succeeded() && error.Error().code == ContainerErrorCode::MissingTiming, "Missing AVC DTS was accepted");
  Check(!Take(mux.TryWrite(video.packets[0])), "First video packet was not accepted");
  Check(Take(mux.TryWrite(video.packets[1])) == audio.track.id, "Interleaver did not request missing audio");
  std::array<std::size_t, 2> cursor{1, 0};
  const std::array inputs{&video, &audio};
  std::size_t track = 1;
  std::size_t attempts = 0;
  while (cursor[0] < video.packets.size() || cursor[1] < audio.packets.size()) {
    Check(++attempts < 300, "Mux interleaver made no progress");
    auto& input = *inputs[track];
    const auto need = Take(mux.TryWrite(input.packets[cursor[track]]));
    if (need) {
      Check(*need == inputs[1 - track]->track.id, "Mux returned an invalid pending track");
      track = 1 - track;
    } else if (++cursor[track] == input.packets.size()) {
      if (track == 1 && !fragmented) Take(mux.EndTrack(input.track.id, 1024, 288));
      else Take(mux.EndTrack(input.track.id));
      track = 1 - track;
    }
  }
  Take(mux.Finish());
  Check(!mux.TryWrite(video.packets[0]).Succeeded(), "Finished writer still accepts input");

  if (!fragmented && !fast_start) {
    auto rejected = MediaDemuxer::Open(Take(file.OpenRead()));
    Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::NeedRandomAccess,
          "Tail metadata did not request random access");
  }
  auto demux = fragmented
      ? Take(MediaDemuxer::Open(Take(file.OpenRead())))
      : Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  Check(demux.Layout() == (fragmented ? layout : ContainerLayout::Default) && demux.Tracks().size() == 2,
        "Wrong MP4 layout or track count");
  if (fast_start) {
    auto sequential = Take(MediaDemuxer::Open(Take(file.OpenRead())));
    std::size_t count = 0;
    while (ReadPacket(sequential)) ++count;
    Check(count == video.packets.size() + audio.packets.size(), "Fast-start MP4 cannot be read sequentially");
  }
  Check(demux.Tracks()[0].descriptions.front().visible == video.track.descriptions.front().visible, "MP4 clean aperture was not retained");
  if (!fragmented) {
    const auto& first = audio.packets.front();
    const auto& last = audio.packets.back();
    const MediaPresentationRange expected{{first.pts->ticks + 1024, 48000},
        {last.pts->ticks + last.duration->ticks - 288, 48000}};
    Check(demux.Tracks()[1].edits == std::vector<MediaTrack::Edit>{
          {{expected.end.ticks - expected.start.ticks, 48000}, MediaTimestamp{1024, 48000}}} && demux.PresentationRange(audio.track.id) == expected,
          "MP4 AAC presentation range includes trimmed packets");
  }
  const auto media_packet = [fragmented](const TrackFixture& input, std::size_t index) {
    auto packet = input.packets[index];
    if (!fragmented) {
      const auto origin = input.packets.front().dts->ticks;
      packet.pts->ticks -= origin;
      packet.dts->ticks -= origin;
    }
    return packet;
  };
  cursor = {};
  std::optional<ContainerPacket> retained;
  std::size_t last_packet_size = 0;
  while (auto item = ReadPacket(demux)) {
    const auto& packet = *item;
    const auto index = packet.track_id - 1;
    Check(index < inputs.size() && cursor[index] < inputs[index]->packets.size(), "Unexpected MP4 packet");
    Compare(packet, media_packet(*inputs[index], cursor[index]++));
    last_packet_size = packet.data.AsBytes().size();
    if (!retained && index == 0) retained = packet;
  }
  Check(cursor[0] == video.packets.size() && cursor[1] == audio.packets.size(), "MP4 packets were lost");
  if (!fragmented) {
    Check(!Take(demux.Read()), "Find or EOF changed the read cursor");
    auto point = Take(demux.FindSeekPoint(1, {1, 24}));
    Check(point && point->presentation_time == *video.packets[0].pts && point->kind == SeekPoint::Kind::Independent,
          "MP4 seek point is not the expected IDR");
    Check(!Take(demux.Read()), "Index query consumed or repositioned input");
    Check(Take(demux.Seek(1, {0, 1}))->byte_offset == point->byte_offset, "MP4 seek chose a different anchor");
    const std::array selection{1u};
    Take(demux.SelectTracks(selection));
    Check(std::get<TrackDecodeStart>(*Take(demux.Read())).track_id == 1, "Seek did not replay the track configuration");
    Compare(*ReadPacket(demux), media_packet(video, 0));
  } else {
    auto index = demux.FindSeekPoint(1, {1, 1});
    Check(!index.Succeeded() && index.Error().code == ContainerErrorCode::IndexUnavailable,
          "Fragmented input reported an index it does not have");
  }
  Take(demux.Close());
  Compare(*retained, media_packet(video, 0));

  if (fragmented) {
    auto indexed = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
    Check(!indexed.PresentationRange(video.track.id), "Unindexed fragments reported sample coverage");
    const auto requirement = Take(MediaMuxer::ValidateOutput(ContainerFormat::Mp4, indexed.Tracks(), {.layout = layout}));
    const std::array selected{video.track.id};
    Take(indexed.SelectTracks(selected));
    Compare(*ReadPacket(indexed), video.packets[0]);
    const auto& second_idr = video.packets[video.packets.size() / 2];
    const auto future = Take(indexed.FindSeekPoint(video.track.id, *video.packets[1].pts, SeekDirection::AtOrAfter));
    Check(future && future->presentation_time == *second_idr.pts && future->kind == SeekPoint::Kind::Independent,
          "Fragment index did not find the next independent sample");
    Compare(*ReadPacket(indexed), video.packets[1]);
    Take(indexed.FindSeekPoint(video.track.id, {INT64_MAX, 1}));
    const auto video_range = indexed.PresentationRange(video.track.id);
    Check(indexed.Duration() && video_range && indexed.PresentationRange(audio.track.id) &&
          !indexed.PresentationRange(0),
          "Fragment index did not establish presentation coverage");
    Check(indexed.Tracks()[0].edits.empty() && indexed.Tracks()[1].edits.empty() &&
          Take(MediaMuxer::ValidateOutput(ContainerFormat::Mp4, indexed.Tracks(), {.layout = layout})) == requirement,
          "Building an index made unedited tracks incompatible with fragmented output");
    auto edited = indexed.Tracks()[0];
    const auto start = video_range->start.Rescale(*edited.timescale)->ticks;
    const auto end = video_range->end.Rescale(*edited.timescale)->ticks;
    edited.edits = {{{start, *edited.timescale}, {}}, {{end - start, *edited.timescale}, video_range->start}};
    Check(Take(MediaMuxer::ValidateOutput(ContainerFormat::Mp4, std::span(&edited, 1), {.layout = layout})) == requirement,
          "Fragmented output rejected a known presentation edit");
    for (const auto* expected : {&second_idr, &video.packets[0], &second_idr}) {
      const auto point = Take(indexed.Seek(video.track.id, *expected->pts));
      Check(point && point->presentation_time == *expected->pts && point->kind == SeekPoint::Kind::Independent,
            "Fragment seek changed its anchor");
      Check(std::get<TrackDecodeStart>(*Take(indexed.Read())).track_id == video.track.id &&
            indexed.PresentationRange(video.track.id) == video_range, "Fragment seek changed the track or its coverage");
      Compare(*ReadPacket(indexed), *expected);
    }

    auto bytes = Take(file.ReadBytes());
    Check(bytes.size() >= last_packet_size + 8, "Missing final fragment data box");
    auto header = std::span(bytes).subspan(bytes.size() - last_packet_size - 8, 8);
    constexpr std::array mdat{std::byte{'m'}, std::byte{'d'}, std::byte{'a'}, std::byte{'t'}};
    Check(std::ranges::equal(header.last(4), mdat), "Expected one sample in the last fragment data box");
    std::ranges::fill(header.first(4), std::byte{0});
    const auto open_ended = Path(path.parent_path() / "open-ended.mp4");
    Check(open_ended.WriteBytes(bytes), "Could not write open-ended MP4 sample");
    auto stream = Take(MediaDemuxer::Open(Take(open_ended.OpenRead())));
    std::size_t packets = 0;
    while (ReadPacket(stream)) ++packets;
    Check(packets == video.packets.size() + audio.packets.size(), "Open-ended media data lost packets");
    Check(!Take(stream.Read()), "Open-ended media data did not remain at EOF");
    Take(stream.Close());

    // The last fragment has a declared sample that can no longer be read in full.
    const auto shortened = path.parent_path() / "truncated.mp4";
    fs::copy_file(path, shortened);
    fs::resize_file(shortened, fs::file_size(shortened) - 1);
    auto truncated = Take(MediaDemuxer::Open(Take(Path(shortened).OpenRead())));
    auto result = truncated.Read();
    while (result.Succeeded() && result.Value()) result = truncated.Read();
    Check(!result.Succeeded() && result.Error().code == ContainerErrorCode::InvalidData,
          "Truncated fragment was treated as EOF");
    auto damaged_index = Take(MediaDemuxer::Open(Take(Path(shortened).OpenRandomAccess())));
    const auto failed = damaged_index.FindSeekPoint(video.track.id, {INT64_MAX, 1});
    Check(!failed.Succeeded() && failed.Error().code == ContainerErrorCode::InvalidData,
          "Truncated fragments produced a seek index");
    Take(damaged_index.SelectTracks(selected));
    Compare(*ReadPacket(damaged_index), video.packets.front());
  }
}

void WriteMp4(const File& file, std::span<const MediaTrack> descriptions, std::span<const ContainerPacket> packets,
              ContainerLayout layout) {
  auto mux = layout == ContainerLayout::Fragmented
      ? Take(MediaMuxer::Open(Take(file.OpenWrite()), ContainerFormat::Mp4, descriptions, {.layout = layout}))
      : Take(MediaMuxer::Open(Take(file.OpenRandomAccess(FileAccessMode::ReadWrite, FileOpenMode::CreateNew)),
                              ContainerFormat::Mp4, descriptions, {.layout = layout}));
  for (const auto& packet : packets) Check(!Take(mux.TryWrite(packet)), "Single-track MP4 write blocked");
  Take(mux.Finish());
}

void DescriptionsAndEdits(const fs::path& path, ContainerLayout layout) {
  using media::detail::Number;
  using media::detail::Put;
  auto video = Fixture(false, true);
  const auto group = video.packets.size() / 2;
  const auto scale = *video.track.timescale;
  const auto origin = video.packets.front().dts->ticks;
  for (auto& packet : video.packets) {
    packet.dts->ticks -= origin;
    packet.pts->ticks -= origin;
  }
  const auto first = *video.packets.front().pts;
  const auto second = *video.packets[group].pts;
  const auto length = video.packets.front().duration->ticks;
  video.track.edits = {{{length, scale}, {}}, {{length, scale}, first},
                       {{length, scale}, {}}, {{2 * length, scale}, second}, {{2 * length, scale}, {}}};
  auto alternate = video.track.descriptions.front();
  alternate.visible = VideoRectangle{4, 2, 56, 44};
  alternate.initialization_data[4] = (alternate.initialization_data[4] & std::byte{0xfc}) | std::byte{1};
  for (auto& packet : std::span(video.packets).subspan(group)) {
    packet.sample_description_index = 2;
    auto nals = packet.data.AsBytes();
    Bytes bytes;
    while (!nals.empty()) {
      const auto size = Number<std::uint32_t>(nals);
      Check(size && size <= UINT16_MAX && size <= nals.size() - 4, "Invalid AVC test packet");
      Put(bytes, static_cast<std::uint16_t>(size));
      media::detail::Append(bytes, nals.subspan(4, size));
      nals = nals.subspan(4 + size);
    }
    packet.data = BytesRef(std::move(bytes));
  }
  video.track.descriptions.push_back(alternate);
  const auto file = Path(path);
  WriteMp4(file, std::span(&video.track, 1), video.packets, layout);
  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto known = reader.Tracks().front().descriptions;
  Check(known.size() == 2 && reader.Tracks().front().edits == video.track.edits && known[1].visible == alternate.visible &&
        known[1].initialization_data == alternate.initialization_data, "MP4 changed its sample descriptions or edits");
  std::vector<MediaPresentationSlice> slices;
  Take(MapToPresentation(video.track.edits, first, {second.ticks + 2 * length, scale}, slices));
  Check(slices.size() == 2 && slices[0].media_start == first && slices[1].media_start == second &&
        slices[0].presentation == MediaPresentationRange{{length, scale}, {2 * length, scale}} &&
        slices[1].presentation == MediaPresentationRange{{3 * length, scale}, {5 * length, scale}},
        "MP4 edit mapping lost a gap or retained media interval");
  Take(MapToPresentation(video.track.edits, {first.ticks + length, scale}, second, slices));
  Check(slices.empty(), "MP4 edit mapping retained excluded media");
  const auto later = Take(reader.Seek(video.track.id, {3 * length, scale}));
  Check(later && later->presentation_time == MediaTimestamp{3 * length, scale} && later->decode_start_pts == second && later->kind == SeekPoint::Kind::Independent,
        "Seek did not map the second edit to its independent sample");
  Check(std::get<TrackDecodeStart>(*Take(reader.Read())).sample_description_index == 2,
        "Seek did not replay the new description");
  Compare(*ReadPacket(reader), video.packets[group]);
  const auto previous = Take(reader.Seek(video.track.id, {length, scale}));
  Check(previous && previous->presentation_time == MediaTimestamp{length, scale} && previous->decode_start_pts == first, "Seek did not map the first edit");
  Check(std::get<TrackDecodeStart>(*Take(reader.Read())).sample_description_index == 1,
        "Backward seek did not restore the original description");
  for (std::size_t i = 0; i < video.packets.size(); ++i) {
    if (i == group) {
      const auto updated = std::get<TrackDecodeStart>(*Take(reader.Read()));
      Check(updated.sample_description_index == 2 && known[updated.sample_description_index - 1].initialization_data == alternate.initialization_data,
            "MP4 omitted the description event before the new packets");
    }
    Compare(*ReadPacket(reader), video.packets[i]);
  }
  Check(!Take(reader.Read()), "MP4 returned extra packets across the edits");
  Check(reader.Duration() == MediaTimestamp{7 * length, scale} &&
        reader.PresentationRange(video.track.id) == MediaPresentationRange{{length, scale}, {5 * length, scale}},
        "The trailing empty edit changed the sample bounds or disappeared from the movie duration");
  if (layout == ContainerLayout::Fragmented) {
    auto streamed = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
    while (Take(streamed.Read())) {}
    Check(streamed.Duration() == reader.Duration() &&
          streamed.PresentationRange(video.track.id) == reader.PresentationRange(video.track.id),
          "Streaming and indexed reads disagree about the trailing edit");
  }
}

void TimelineMapping() {
  const std::array<MediaTrack::Edit, 1> edits{{{{9000000003, 3000000001u}, MediaTimestamp{0, 4000000000u}}}};
  std::vector<MediaPresentationSlice> slices;
  Take(MapToPresentation(edits, {2000000000, 2000000000u}, {6000000002, 3000000001u}, slices));
  Check(slices.size() == 1 && slices[0].media_start == MediaTimestamp{1, 1} &&
        slices[0].presentation == MediaPresentationRange{{1, 1}, {2, 1}},
        "Equivalent rational clocks changed the presentation mapping");
}

void AacEditSeek(const fs::path& path, ContainerLayout layout) {
  auto audio = Fixture(true, false);
  constexpr std::uint32_t scale = 48000;
  constexpr std::int64_t second = 3000 * 1024;
  audio.track.edits = {{{1, 1}, MediaTimestamp{1024, scale}}, {{1, 1}, {}},
                       {{1, 1}, MediaTimestamp{second, scale}}};
  std::vector<ContainerPacket> packets(3048, audio.packets.front());
  for (std::size_t i = 0; i < packets.size(); ++i)
    packets[i].pts = packets[i].dts = MediaTimestamp{static_cast<std::int64_t>(i) * 1024, scale};
  const auto file = Path(path);
  WriteMp4(file, std::span(&audio.track, 1), packets, layout);
  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto id = audio.track.id;
  for (const auto [time, direction] : {std::pair{MediaTimestamp{2, 1}, SeekDirection::AtOrBefore},
                                       {MediaTimestamp{3, 2}, SeekDirection::AtOrAfter}}) {
    const auto anchor = Take(reader.FindSeekPoint(id, time, direction));
    Check(anchor && anchor->presentation_time == MediaTimestamp{2, 1} &&
          anchor->decode_start_pts == MediaTimestamp{second - 1024, scale} &&
          anchor->kind == SeekPoint::Kind::NeedsPreroll, "AAC seek did not choose preroll in the second media interval");
    const auto point = Take(reader.Seek(id, time, direction));
    Check(point && point->decode_start_pts == anchor->decode_start_pts &&
          std::get<TrackDecodeStart>(*Take(reader.Read())).track_id == id, "AAC seek did not replay its decode start");
    Check(ReadPacket(reader)->pts == anchor->decode_start_pts &&
          ReadPacket(reader)->pts == MediaTimestamp{second, scale}, "AAC seek read packets from the wrong edit");
  }
  const auto first = Take(reader.Seek(id, {0, 1}));
  Check(first && first->presentation_time == MediaTimestamp{0, 1} &&
        first->decode_start_pts == MediaTimestamp{0, scale}, "AAC backward seek did not restore the initial preroll");
}

void FragmentedAacTrim(const fs::path& path) {
  auto audio = Fixture(true, true);
  const auto scale = *audio.track.descriptions.front().sample_rate;
  audio.track.priming_samples = 128;
  audio.track.padding_samples = 173;
  const auto start = audio.packets.front().pts->ticks + 128;
  const auto end = audio.packets.back().pts->ticks + audio.packets.back().duration->ticks - 173;
  const MediaPresentationRange range{{start, scale}, {end, scale}};
  audio.track.edits = {{{start, scale}, {}}, {{end - start, scale}, MediaTimestamp{start, scale}}};
  const auto file = Path(path);
  WriteMp4(file, std::span(&audio.track, 1), audio.packets, ContainerLayout::Fragmented);
  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto id = audio.track.id;
  Take(reader.FindSeekPoint(id, {INT64_MAX, 1}));
  Check(reader.PresentationRange(id) == range && reader.Tracks().front().edits == audio.track.edits,
        "Fragmented AAC lost its exact priming or tail trim");
  for (const auto& expected : audio.packets) Compare(*ReadPacket(reader), expected);
  const auto copy = Path(path.parent_path() / "trim-readback.m4a");
  WriteMp4(copy, reader.Tracks(), audio.packets, ContainerLayout::Default);
  auto readback = Take(MediaDemuxer::Open(Take(copy.OpenRandomAccess())));
  Check(readback.PresentationRange(id) == range && readback.Tracks().front().edits.size() == 2 &&
        readback.Tracks().front().edits.back().media_start == MediaTimestamp{128, scale},
        "M4A copy lost the fragmented edit");
}

void AppendFile(const fs::path& path, std::span<const std::byte> data) {
  std::ofstream file(path, std::ios::binary | std::ios::app);
  file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  Check(bool(file), "Could not append a fragment test file");
}

void FragmentSeekAndSharedMedia(const fs::path& path) {
  using namespace media::detail;
  auto fixture = Fixture(false, false);
  fixture.track.timescale = 1;
  const auto id = fixture.track.id;
  constexpr std::array order{2, 0, 1};
  std::array<ContainerPacket, order.size()> packets;
  for (std::size_t i = 0; i < order.size(); ++i) {
    packets[i] = fixture.packets.front();
    packets[i].pts = MediaTimestamp{order[i], 1};
    packets[i].dts = MediaTimestamp{static_cast<std::int64_t>(i), 1};
    packets[i].duration = MediaTimestamp{1, 1};
  }
  const auto file = Path(path / "reordered-fragments.mp4");
  WriteMp4(file, std::span(&fixture.track, 1), packets, ContainerLayout::Fragmented);
  for (const auto direction : {SeekDirection::AtOrBefore, SeekDirection::AtOrAfter}) {
    auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
    const auto target = *packets.back().pts;
    const auto point = Take(reader.FindSeekPoint(id, target, direction));
    Check(point && point->presentation_time == target, "A later fragment's reordered sync picture was skipped");
    const auto anchor = Take(reader.Seek(id, target, direction));
    Check(anchor && anchor->byte_offset == point->byte_offset &&
          std::holds_alternative<TrackDecodeStart>(*Take(reader.Read())), "The seek lost its reordered sync picture");
    Compare(*ReadPacket(reader), packets.back());
  }

  // Place two consecutive moofs before a single mdat and adjust their relative run offsets.
  const auto bytes = Take(file.ReadBytes());
  const ByteView data(bytes);
  const auto skip = [&](std::size_t at) { return at + Number<std::uint32_t>(data, at); };
  const auto first = skip(skip(0)), first_media = skip(first), second = skip(first_media);
  const auto second_media = skip(second), third = skip(second_media);
  const auto patch_run = [](Bytes& moof, std::uint32_t offset) {
    const auto tag = std::as_bytes(std::span("trun", 4));
    const auto run = std::ranges::search(moof, tag);
    Check(!run.empty(), "Missing shared-media test run");
    SetU32(moof, static_cast<std::size_t>(run.begin() - moof.begin()) + 12, offset);
  };
  Bytes first_moof(data.begin() + first, data.begin() + first_media);
  Bytes second_moof(data.begin() + second, data.begin() + second_media);
  const auto first_bytes = data.subspan(first_media + 8, second - first_media - 8);
  const auto second_bytes = data.subspan(second_media + 8, third - second_media - 8);
  patch_run(first_moof, static_cast<std::uint32_t>(first_moof.size() + second_moof.size() + 8));
  patch_run(second_moof, static_cast<std::uint32_t>(second_moof.size() + first_bytes.size() + 8));
  Bytes shared(data.begin(), data.begin() + first);
  Append(shared, first_moof);
  Append(shared, second_moof);
  Box(shared, "mdat", [&] {
    Append(shared, first_bytes);
    Append(shared, second_bytes);
  });
  const auto complete = shared.size();
  Append(shared, data.subspan(third));

  const auto combined = Path(path / "shared-mdat.mp4");
  Check(combined.WriteBytes(shared), "Could not stage shared media data");
  auto reader = Take(MediaDemuxer::Open(Take(combined.OpenRandomAccess())));
  for (const auto& packet : packets) Compare(*ReadPacket(reader), packet);
  Check(!Take(reader.Read()), "Reading shared media produced extra packets");
  const auto point = Take(reader.Seek(id, *packets[1].pts));
  Check(point && point->presentation_time == *packets[1].pts && std::holds_alternative<TrackDecodeStart>(*Take(reader.Read())),
        "The fragment index did not include the second run in shared media");
  Compare(*ReadPacket(reader), packets[1]);

  const auto growing = path / "shared-mdat-growing.mp4";
  AppendFile(growing, ByteView(shared).first(complete - 1));
  auto live = Take(MediaDemuxer::Open(Take(Path(growing).OpenRandomAccess()), {}, ContainerInputMode::Growing));
  Check(!Take(live.Read()), "A partial shared mdat exposed packets");
  AppendFile(growing, ByteView(shared).subspan(complete - 1));
  for (const auto& packet : packets) Compare(*ReadPacket(live), packet);
}

void GrowingAndIndexedMp4(const fs::path& path) {
  using namespace media::detail;
  auto fixture = Fixture(false, false);
  const auto scale = *fixture.track.timescale;
  const auto id = fixture.track.id;
  auto first = fixture.packets.front();
  first.pts = first.dts = MediaTimestamp{0, scale};
  auto second = first;
  second.pts = second.dts = *first.duration;
  const std::array packets{first, second};
  fixture.track.edits = {{{2 * first.duration->ticks, scale}, MediaTimestamp{0, scale}}};
  const auto file = Path(path / "index-source.mp4");
  WriteMp4(file, std::span(&fixture.track, 1), packets, ContainerLayout::Fragmented);
  const auto bytes = Take(file.ReadBytes());
  const ByteView data(bytes);
  const auto skip = [&](std::size_t at) { return at + Number<std::uint32_t>(data, at); };
  const auto init = skip(skip(0)), boundary = skip(skip(init));
  const auto growing = path / "growing.mp4";
  AppendFile(growing, data.first(boundary + 3));
  auto reader = Take(MediaDemuxer::Open(Take(Path(growing).OpenRandomAccess()), {}, ContainerInputMode::Growing));
  Compare(*ReadPacket(reader), first);
  Check(!Take(reader.Read()) && !Take(reader.FindSeekPoint(id, *second.pts, SeekDirection::AtOrAfter)),
        "A partial fragment became visible");
  AppendFile(growing, data.subspan(boundary + 3, data.size() - boundary - 4));
  Check(!Take(reader.Read()), "A fragment with a partial mdat became visible");
  AppendFile(growing, data.last(1));
  Check(Take(reader.FindSeekPoint(id, *second.pts, SeekDirection::AtOrAfter))->presentation_time == *second.pts,
        "The index did not extend after append");
  Compare(*ReadPacket(reader), second);
  Check(Take(reader.Seek(id, *first.pts))->presentation_time == *first.pts, "Growing input lost its earlier index");
  Check(std::holds_alternative<TrackDecodeStart>(*Take(reader.Read())), "Growing seek did not replay the description");
  Compare(*ReadPacket(reader), first);

  Bytes index;
  FullBox(index, "sidx", 0, [&] {
    Put(index, id);
    Put(index, scale);
    Put(index, 0u);
    Put(index, 0u);
    Put<std::uint16_t>(index, 0);
    Put<std::uint16_t>(index, 2);
    for (auto size : {boundary - init, data.size() - boundary}) {
      Put(index, static_cast<std::uint32_t>(size));
      Put(index, static_cast<std::uint32_t>(first.duration->ticks));
      Put(index, 0x90000000u);
    }
  });
  const auto embedded = path / "embedded-index.mp4";
  AppendFile(embedded, data.first(init));
  AppendFile(embedded, index);
  auto broken = Bytes(data.begin() + init, data.begin() + boundary);
  const auto tfhd = std::ranges::search(broken, std::array{std::byte{'t'}, std::byte{'f'}, std::byte{'h'}, std::byte{'d'}});
  Check(!tfhd.empty(), "Missing test fragment header");
  SetU32(broken, static_cast<std::size_t>(tfhd.begin() - broken.begin()) + 8, 999);
  AppendFile(embedded, broken);
  AppendFile(embedded, data.subspan(boundary));
  auto direct = Take(MediaDemuxer::Open(Take(Path(embedded).OpenRandomAccess())));
  Check(Take(direct.Seek(id, *second.pts))->presentation_time == *second.pts, "Valid embedded index did not jump to its fragment");
  Check(std::holds_alternative<TrackDecodeStart>(*Take(direct.Read())), "Embedded seek did not replay the description");
  Compare(*ReadPacket(direct), second);

#if !defined(_WIN32)
  const auto large = path / "sparse.mp4";
  AppendFile(large, data.first(init));
  constexpr std::uint64_t free_size = 0x100000000ull;
  Bytes free_header;
  Put(free_header, 1u);
  Put(free_header, Tag("free"));
  Put(free_header, free_size);
  AppendFile(large, free_header);
  fs::resize_file(large, init + free_size);
  AppendFile(large, data.subspan(init));
  auto sparse = Take(MediaDemuxer::Open(Take(Path(large).OpenRandomAccess())));
  const auto point = Take(sparse.Seek(id, *second.pts));
  Check(point && point->byte_offset && *point->byte_offset > UINT32_MAX, "Sparse MP4 lost its 64-bit seek offset");
  Check(std::holds_alternative<TrackDecodeStart>(*Take(sparse.Read())), "Sparse seek did not replay the description");
  Compare(*ReadPacket(sparse), second);
#endif
}

void Wave(const fs::path& path, ContainerFormat format) {
  MediaTrack track;
  track.descriptions.resize(1);
  track.id = 1;
  track.kind = TrackKind::Audio;
  track.descriptions.front().codec = format == ContainerFormat::Rf64 ? CodecId::PcmS24Le : CodecId::PcmU8;
  track.descriptions.front().sample_rate = 48000;
  track.descriptions.front().channel_count = format == ContainerFormat::Rf64 ? 6 : 1;
  const std::array tracks{track};
  const auto frame_bytes = format == ContainerFormat::Rf64 ? 18 : 1;
  Bytes bytes(3 * frame_bytes);
  for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::byte>(i);
  auto mux = Take(MediaMuxer::Open(Output(path), format, tracks));
  auto retained = BytesRef(bytes);
  Check(!Take(mux.TryWrite({1, retained, {}, {}, {}, {}})), "WAVE packet was not accepted");
  Take(mux.Finish());

  auto sequential = Take(MediaDemuxer::Open(Take(Path(path).OpenRead())));
  Check(sequential.Format() == format && sequential.Tracks()[0].descriptions.front().codec == track.descriptions.front().codec &&
        sequential.Tracks()[0].descriptions.front().channel_count == track.descriptions.front().channel_count && sequential.Duration() == MediaTimestamp{3, 48000},
        "WAVE metadata differs after round trip");
  auto packet = *ReadPacket(sequential);
  Check(std::ranges::equal(packet.data.AsBytes(), bytes), "WAVE data differs after round trip");
  Check(!Take(sequential.Read()) && !Take(sequential.Read()), "WAVE EOF or alignment pad is incorrect");

  auto demux = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
  const auto point = Take(demux.Seek(1, {3, 96000}, SeekDirection::AtOrAfter));
  Check(point && point->presentation_time == MediaTimestamp{2, 48000} && point->kind == SeekPoint::Kind::Independent,
        "WAVE seek did not land on the expected sample");
  Check(std::get<TrackDecodeStart>(*Take(demux.Read())).track_id == 1, "WAVE seek did not replay track description");
  packet = *ReadPacket(demux);
  Check(packet.pts == MediaTimestamp{2, 48000} &&
        std::ranges::equal(packet.data.AsBytes(), std::span(bytes).last(frame_bytes)), "WAVE seek payload differs");
}

#if !defined(_WIN32)
void SparseWave64(const fs::path& directory) {
  const auto ordinary = directory / "small.w64";
  Wave(ordinary, ContainerFormat::Wave64);
  auto bytes = Take(Path(ordinary).ReadBytes());
  const auto find = [&](std::string_view name) {
    const auto tag = std::as_bytes(std::span(name.data(), name.size()));
    const auto match = std::ranges::search(bytes, tag);
    Check(!match.empty(), "Wave64 fixture is missing a chunk");
    return static_cast<std::size_t>(match.begin() - bytes.begin());
  };
  const auto data = find("data"), fact = find("fact"), payload = data + 24;
  constexpr std::uint64_t frames = 0x100000003ull;
  const auto patch = [&](std::size_t offset, std::uint64_t value) {
    for (unsigned byte = 0; byte < 8; ++byte) bytes[offset + byte] = std::byte((value >> (byte * 8)) & 255);
  };
  patch(16, payload + frames + 5);
  patch(data + 16, frames + 24);
  patch(fact + 24, frames);
  const auto large = directory / "sparse.w64";
  AppendFile(large, std::span(bytes).first(payload));
  fs::resize_file(large, payload + frames - 1);
  constexpr std::array tail{std::byte{0x71}, std::byte{}, std::byte{}, std::byte{}, std::byte{}, std::byte{}};
  AppendFile(large, tail);
  auto reader = Take(MediaDemuxer::Open(Take(Path(large).OpenRandomAccess())));
  Check(reader.Duration() == MediaTimestamp{frames, 48000}, "Wave64 lost its 64-bit sample count");
  const auto point = Take(reader.Seek(1, {frames - 1, 48000}));
  const auto packet = ReadPacket(reader);
  Check(point && point->byte_offset == payload + frames - 1 && packet && packet->duration == MediaTimestamp{1, 48000} &&
        std::ranges::equal(packet->data.AsBytes(), std::span(tail).first(1)), "Wave64 seek did not reach the sample beyond 4 GiB");
  Check(!ReadPacket(reader), "Wave64 returned alignment padding as PCM");
}
#endif

void PcmContainers(const fs::path& directory) {
  struct Mapping { ContainerFormat container; CodecId codec; };
  constexpr Mapping mappings[]{
      {ContainerFormat::Aiff, CodecId::PcmS16Be}, {ContainerFormat::Aiff, CodecId::PcmS24Be},
      {ContainerFormat::Aiff, CodecId::PcmS32Be}, {ContainerFormat::Caf, CodecId::PcmS16Le},
      {ContainerFormat::Caf, CodecId::PcmS16Be}, {ContainerFormat::Caf, CodecId::PcmS24Le},
      {ContainerFormat::Caf, CodecId::PcmS24Be}, {ContainerFormat::Caf, CodecId::PcmS32Le},
      {ContainerFormat::Caf, CodecId::PcmS32Be}, {ContainerFormat::Caf, CodecId::PcmF32Le},
      {ContainerFormat::Caf, CodecId::PcmF32Be},
  };
  unsigned index = 0;
  for (const auto [format, codec] : mappings) {
    const auto path = directory / ("pcm-" + std::to_string(++index));
    const unsigned channels = index % 2 + 1, rate = index % 2 ? 44100 : 48000;
    const auto stride = huxerui::media::detail::DescribePackedPcm(codec).bits / 8 * channels;
    const MediaTrack track{.id = 1, .kind = TrackKind::Audio, .descriptions = {{
        .codec = codec, .sample_rate = rate, .channel_count = channels}}};
    Bytes bytes(3 * stride);
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::byte>(i * 19);
    auto mux = Take(MediaMuxer::Open(Output(path), format, std::span(&track, 1)));
    Check(!mux.TryWrite({1, BytesRef(Bytes(1))}).Succeeded(), "PCM writer accepted an incomplete sample frame");
    Check(!Take(mux.TryWrite({1, BytesRef(bytes), MediaTimestamp{0, rate}, {}, MediaTimestamp{3, rate}, true})),
          "PCM writer requested another track");
    Take(mux.Finish());
    auto reader = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
    const auto metadata = reader.Tracks().front().descriptions.front();
    Check(reader.Format() == format && metadata.codec == codec && metadata.channel_count == channels &&
          metadata.sample_rate == rate && reader.Duration() == MediaTimestamp{3, rate}, "PCM container geometry changed");
    const auto original = ReadPacket(reader);
    Check(original && std::ranges::equal(original->data.AsBytes(), bytes) && !ReadPacket(reader), "PCM sample bytes changed");
    for (const auto direction : {SeekDirection::AtOrBefore, SeekDirection::AtOrAfter, SeekDirection::AtOrBefore}) {
      const auto point = Take(reader.Seek(1, {3, rate * 2}, direction));
      const auto expected = direction == SeekDirection::AtOrBefore ? 1u : 2u;
      const auto packet = ReadPacket(reader);
      Check(point && point->presentation_time == MediaTimestamp{expected, rate} && packet &&
            std::ranges::equal(packet->data.AsBytes(), std::span(bytes).subspan(expected * stride)), "PCM seek landed off the sample grid");
    }
  }
}

void CafPacketDurations(const fs::path& directory) {
  const auto fixture = Path(fs::path(MEDIA_FIXTURES) / "container" / "tagged-alac.m4a");
  auto source = Take(MediaDemuxer::Open(Take(fixture.OpenRandomAccess())));
  auto track = source.Tracks().front();
  track.edits.clear();
  std::vector<ContainerPacket> packets;
  while (auto packet = ReadPacket(source)) packets.push_back(std::move(*packet));
  Check(packets.size() == 3 && packets.back().duration == MediaTimestamp{2368, 96000}, "ALAC short-tail fixture changed");
  const auto short_path = directory / "shortened.caf";
  auto shortened = Take(MediaMuxer::Open(Output(short_path), ContainerFormat::Caf, std::span(&track, 1)));
  for (auto packet : packets) {
    if (packet.duration == MediaTimestamp{2368, 96000}) packet.duration = MediaTimestamp{2351, 96000};
    Check(!Take(shortened.TryWrite(packet)), "CAF did not accept the authored tail interval");
  }
  Take(shortened.Finish());
  auto cut = Take(MediaDemuxer::Open(Take(Path(short_path).OpenRandomAccess())));
  Check(cut.Duration() == MediaTimestamp{10543, 96000} && cut.Tracks().front().padding_samples == 17,
        "CAF lost the difference between the coded and authored tail");

  const auto fractional_path = directory / "fractional-edit.caf";
  track.edits = {{{17, 200000}, MediaTimestamp{11, 200000}}};
  auto fractional = Take(MediaMuxer::Open(Output(fractional_path), ContainerFormat::Caf, std::span(&track, 1)));
  for (const auto& packet : packets)
    Check(!Take(fractional.TryWrite(packet)), "CAF rejected an original packet with a fractional edit");
  Take(fractional.Finish());
  auto edited = Take(MediaDemuxer::Open(Take(Path(fractional_path).OpenRandomAccess())));
  Check(edited.Duration() == MediaTimestamp{8, 96000} && edited.Tracks().front().priming_samples == 6,
        "CAF did not round both ends of the edit up to sample boundaries");
  track.edits.clear();

  std::rotate(packets.begin(), std::prev(packets.end()), packets.end());
  const auto variable_path = directory / "variable.caf";
  auto variable = Take(MediaMuxer::Open(Output(variable_path), ContainerFormat::Caf, std::span(&track, 1)));
  std::int64_t position = 0;
  for (auto& packet : packets) {
    packet.pts = packet.dts = MediaTimestamp{position, 96000};
    Check(!Take(variable.TryWrite(packet)), "CAF did not accept a short packet before the tail");
    position += packet.duration->Rescale(96000)->ticks;
  }
  Take(variable.Finish());
  auto reader = Take(MediaDemuxer::Open(Take(Path(variable_path).OpenRandomAccess())));
  Check(reader.Duration() == MediaTimestamp{10560, 96000}, "CAF variable packet durations changed");
  const auto point = Take(reader.Seek(1, {2368, 96000}, SeekDirection::AtOrBefore));
  const auto packet = ReadPacket(reader);
  Check(point && point->decode_start_pts == packets[1].pts && packet && packet->duration == packets[1].duration &&
        std::ranges::equal(packet->data.AsBytes(), packets[1].data.AsBytes()), "CAF variable packet table lost a seek boundary");
  auto malformed = Take(Path(variable_path).ReadBytes());
  malformed.pop_back();
  const auto broken = Path(directory / "truncated-pakt.caf");
  Check(broken.WriteBytes(malformed), "Could not stage truncated CAF packet table");
  const auto rejected = MediaDemuxer::Open(Take(broken.OpenRandomAccess()));
  Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::InvalidData, "CAF accepted a truncated packet table");
}

void Adts(const fs::path& path) {
  auto audio = Fixture(true, false);
  audio.track.id = 1;
  const std::array tracks{audio.track};
  auto mux = Take(MediaMuxer::Open(Take(Path(path).OpenWrite()), ContainerFormat::Adts, tracks));
  std::int64_t next = 0;
  for (auto& packet : audio.packets) {
    packet.track_id = 1;
    packet.pts = packet.dts = MediaTimestamp{next, 48000};
    packet.duration = MediaTimestamp{1024, 48000};
    Check(!Take(mux.TryWrite(packet)), "ADTS packet was not accepted");
    next += 1024;
  }
  auto trim = mux.EndTrack(1, 1024);
  Check(!trim.Succeeded() && trim.Error().code == ContainerErrorCode::Unsupported, "ADTS silently discarded trim");
  Take(mux.Finish());

  auto demux = Take(MediaDemuxer::Open(Take(Path(path).OpenRead())));
  Check(demux.Format() == ContainerFormat::Adts && demux.Tracks()[0].descriptions.front().initialization_data == audio.track.descriptions.front().initialization_data,
        "Wrong ADTS configuration");
  for (const auto& packet : audio.packets) Compare(*ReadPacket(demux), packet);
  Check(!Take(demux.Read()) && demux.Duration() == MediaTimestamp{next, 48000}, "Wrong ADTS end or duration");
}

void ImportedAdts(const fs::path& directory) {
  using namespace media::detail;
  const auto source = Path(fs::path(MEDIA_FIXTURES) / "container" / "import-heaac-v2.aac");
  const auto original = Take(source.ReadBytes());
  const auto first_size = (Number<std::uint32_t>(original, 2) >> 5) & 0x1fff;
  Check((Number<std::uint8_t>(original, 1) & 9) == 9, "HE-AAC v2 fixture must have an unprotected MPEG-2 header");
  Bytes tagged{std::byte{'I'}, std::byte{'D'}, std::byte{'3'}, std::byte{4}, std::byte{}, std::byte{},
               std::byte{}, std::byte{}, std::byte{}, std::byte{}};
  const auto clock_offset = tagged.size();
  Append(tagged, ByteView(original).first(7));
  tagged[clock_offset + 1] &= std::byte{0xfe};
  const auto larger = first_size + 2;
  tagged[clock_offset + 3] = (tagged[clock_offset + 3] & std::byte{0xfc}) | std::byte(larger >> 11);
  tagged[clock_offset + 4] = std::byte((larger >> 3) & 255);
  tagged[clock_offset + 5] = (tagged[clock_offset + 5] & std::byte{0x1f}) | std::byte((larger & 7) << 5);
  tagged.insert(tagged.end(), {std::byte{0x19}, std::byte{0x37}});
  Append(tagged, ByteView(original).subspan(7));
  const auto file = Path(directory / "tagged-crc.aac");
  Check(file.WriteBytes(tagged), "Could not stage ID3-prefixed CRC-protected ADTS");

  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto indexed_range = reader.PresentationRange(1);
  Check(reader.Format() == ContainerFormat::Adts && reader.Duration() == MediaTimestamp{16384, 24000} &&
        indexed_range && indexed_range->start == MediaTimestamp{0, 1} &&
        indexed_range->end == reader.Duration(), "ADTS index lost the initial presentation range");
  const auto tracks = reader.Tracks();
  const auto& description = tracks.front().descriptions.front();
  Check(description.codec == CodecId::Aac && description.sample_rate == 24000 && description.channel_count == 1,
        "ADTS description misidentified the HE-AAC v2 core");
  const auto query = Take(reader.FindSeekPoint(1, {7000, 24000}, SeekDirection::AtOrAfter));
  Check(query && query->presentation_time == MediaTimestamp{7168, 24000} &&
        query->decode_start_pts == MediaTimestamp{6144, 24000}, "ADTS index missed an AAC preroll frame");
  const auto index = *ReadPacket(reader);
  Check(index.pts == MediaTimestamp{0, 1} && std::ranges::equal(index.adts_header.AsBytes(), ByteView(tagged).subspan(10, 9)) &&
        std::ranges::equal(index.data.AsBytes(), ByteView(original).subspan(7, first_size - 7)),
        "Non-consuming ADTS query changed the stream or lost its original bytes");

  for (const auto frame : {12, 2, 15, 0}) {
    const auto point = Take(reader.Seek(1, {1024 * frame, 24000}));
    const auto start = Take(reader.Read());
    const auto packet = ReadPacket(reader);
    Check(point && point->presentation_time == MediaTimestamp{1024 * frame, 24000} &&
          point->decode_start_pts == MediaTimestamp{1024 * std::max(0, frame - 1), 24000} &&
          start && std::get<TrackDecodeStart>(*start).sample_description_index == 1 &&
          packet && packet->pts == point->decode_start_pts, "Repeated ADTS seek did not restart the decode sequence");
  }
  auto sequential = Take(MediaDemuxer::Open(Take(file.OpenRead())));
  Check(!sequential.Duration() && !sequential.PresentationRange(1), "Sequential ADTS exposed an invented initial duration");
  while (ReadPacket(sequential)) {}
  const auto range = sequential.PresentationRange(1);
  Check(range && range->end == reader.Duration(), "Sequential ADTS did not publish the final presentation range");
  tagged.pop_back();
  Check(file.WriteBytes(tagged), "Could not stage truncated ADTS");
  const auto truncated = MediaDemuxer::Open(Take(file.OpenRandomAccess()));
  Check(!truncated.Succeeded() && truncated.Error().code == ContainerErrorCode::InvalidData,
        "ADTS index accepted a truncated payload");
}

void AdtsAcrossPes(const fs::path& directory) {
  using namespace media::detail;
  const auto original = Take(Path(fs::path(MEDIA_FIXTURES) / "container" / "import-heaac-v2.aac").ReadBytes());
  const auto size = (Number<std::uint32_t>(original, 2) >> 5) & 0x1fff;
  const auto frame = ByteView(original).first(size);
  Bytes transport;
  const auto packet = [&](unsigned pid, unsigned continuity, ByteView payload) {
    const auto adaptation = 183 - payload.size();
    transport.insert(transport.end(), {std::byte{0x47}, std::byte(0x40 | (pid >> 8)), std::byte(pid & 255),
                                      std::byte(0x30 | continuity), std::byte(adaptation)});
    if (adaptation) {
      transport.push_back(std::byte{0});
      transport.insert(transport.end(), adaptation - 1, std::byte{255});
    }
    Append(transport, payload);
  };
  const auto table = [&](unsigned pid, std::initializer_list<unsigned> fields) {
    Bytes data{std::byte{0}};
    std::uint32_t crc = UINT32_MAX;
    for (const auto byte : fields) {
      data.push_back(std::byte(byte));
      crc ^= byte << 24;
      for (unsigned bit = 0; bit < 8; ++bit) crc = (crc << 1) ^ ((crc >> 31) ? 0x04c11db7u : 0);
    }
    Put(data, crc);
    packet(pid, 0, data);
  };
  table(0, {0x00, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xf0, 0x00});
  table(0x1000, {0x02, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 0, 0xf0, 0, 0x0f, 0xe1, 0, 0xf0, 0});
  Bytes prefix{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xc0}, std::byte{0}, std::byte{11},
               std::byte{0x80}, std::byte{0x80}, std::byte{5}, std::byte{0x21}, std::byte{0}, std::byte{1},
               std::byte{0}, std::byte{1}};
  Append(prefix, frame.first(3));
  packet(0x100, 0, prefix);
  Bytes suffix{std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0xc0}, std::byte{0}, std::byte(size),
               std::byte{0x80}, std::byte{0}, std::byte{0}};
  Append(suffix, frame.subspan(3));
  packet(0x100, 1, suffix);
  const auto path = Path(directory / "adts-across-pes.ts");
  Check(path.WriteBytes(transport), "Could not stage an ADTS header split across transport PES");
  auto reader = Take(MediaDemuxer::Open(Take(path.OpenRandomAccess())));
  const auto audio = ReadPacket(reader);
  Check(audio && audio->pts == MediaTimestamp{0, 1} && audio->duration == MediaTimestamp{1024, 24000} &&
        std::ranges::equal(audio->adts_header.AsBytes(), frame.first(7)) &&
        std::ranges::equal(audio->data.AsBytes(), frame.subspan(7)) && !ReadPacket(reader),
        "MPEG-TS lost audio bytes or timing across PES boundaries");
}

void ImportedCompressedAudio(const fs::path& directory) {
  using namespace media::detail;
  const auto fixtures = fs::path(MEDIA_FIXTURES) / "container";
  const auto open = [&](const char* name) {
    return Take(MediaDemuxer::Open(Take(Path(fixtures / name).OpenRandomAccess())));
  };
  const auto check_group = [&](const auto& names, bool aac) {
    const std::array codecs = aac ? std::array{CodecId::Aac, CodecId::Aac, CodecId::Aac} :
        std::array{CodecId::Ac3, CodecId::Eac3, CodecId::Dts};
    const auto counts = aac ? std::array{16u, 16u, 25u} : std::array{7u, 7u, 16u};
    const std::array configs{
        Bytes{std::byte{0x13}, std::byte{0x10}, std::byte{0x56}, std::byte{0xe5}, std::byte{0x98}},
        Bytes{std::byte{0x13}, std::byte{0x08}, std::byte{0x56}, std::byte{0xe5}, std::byte{0x9d}, std::byte{0x48}, std::byte{0x80}},
        Bytes{std::byte{0x11}, std::byte{0xb0}, std::byte{0x56}, std::byte{0xe5}, std::byte{0x00}}};
    std::array<std::vector<ContainerPacket>, 3> original;
    for (const auto* name : names) {
      auto reader = open(name);
      const auto tracks = reader.Tracks();
      Check(tracks.size() == 4 && tracks.front().kind == TrackKind::Video, "Import lost a video or audio track");
      const auto ts = reader.Format() == ContainerFormat::MpegTs;
      for (std::size_t i = 0; i < codecs.size(); ++i) {
        const auto& track = tracks[i + 1];
        const auto& description = track.descriptions.front();
        Check(track.kind == TrackKind::Audio && description.codec == codecs[i], "Wrong imported audio codec");
        if (aac && !ts) {
          Check(description.initialization_data == configs[i] && description.sample_rate == 48000 &&
                description.channel_count == (i == 2 ? 6u : 2u), "AAC import changed the ASC or decoded format");
        } else if (!aac && reader.Format() == ContainerFormat::Mp4 && i < 2) {
          Check(description.sample_entry == (i == 0 ? "ac-3" : "ec-3") && !description.initialization_data.empty(),
                "MP4 lost its Dolby decoder configuration");
        }
        Take(reader.SelectTracks(std::span(&track.id, 1)));
        auto linear = open(name);
        Take(linear.SelectTracks(std::span(&track.id, 1)));
        std::vector<ContainerPacket> packets;
        while (auto packet = ReadPacket(linear)) {
          Check(packet->pts && packet->duration && packet->duration->ticks > 0 &&
                (packet->dts.has_value() == (reader.Format() != ContainerFormat::Matroska)),
                "Imported audio lost its timing or invented Matroska DTS");
          const bool has_adts = !packet->adts_header.AsBytes().empty();
          Check(has_adts == (ts && aac), "Wrong ADTS header retention in transport packets");
          packets.push_back(std::move(*packet));
        }
        Check(packets.size() == counts[i], "Import changed the audio packet count");
        if (original[i].empty()) original[i] = packets;
        for (std::size_t k = 0; k < packets.size(); ++k)
          Check(std::ranges::equal(packets[k].data.AsBytes(), original[i][k].data.AsBytes()),
                "Import changed an audio packet payload");
        for (const auto index : {packets.size() - 2, std::size_t{3}}) {
          const auto point = Take(reader.Seek(track.id, *packets[index].pts));
          const auto result = ReadPacket(reader);
          Check(point && result && result->pts == point->decode_start_pts &&
                std::ranges::any_of(packets, [&](const ContainerPacket& packet) {
                  return packet.pts == result->pts && packet.dts == result->dts &&
                         std::ranges::equal(packet.data.AsBytes(), result->data.AsBytes());
                }), "Audio seek did not return the original audio packet at its decode start");
        }
      }
    }
  };
  check_group(std::array{"import-aac-profiles.mp4", "import-aac-profiles-frag.mp4", "import-aac-profiles.mov",
                         "import-aac-profiles.mkv", "import-aac-profiles.ts"}, true);
  check_group(std::array{"import-surround-tracks.mp4", "import-surround-tracks.mkv", "import-surround-tracks.ts"}, false);
  auto pce = open("import-aac-pce.m4a");
  Check(pce.Tracks().front().descriptions.front().channel_count == 6, "AAC program configuration lost its channel count");

  for (const auto* name : {"import-aac-profiles.mp4", "import-aac-profiles-frag.mp4"}) {
    auto opaque = Take(Path(fixtures / name).ReadBytes());
    const auto tag = std::as_bytes(std::span("mp4a", 4));
    const auto entry = std::ranges::search(opaque, tag);
    Check(!entry.empty(), "Missing AAC sample entry in fixture");
    std::ranges::copy(std::as_bytes(std::span("zzzz", 4)), entry.begin());
    const auto path = Path(directory / "unknown-audio.mp4");
    Check(path.WriteBytes(opaque), "Could not stage an unknown MP4 audio sample entry");
    auto reader = Take(MediaDemuxer::Open(Take(path.OpenRandomAccess())));
    const auto tracks = reader.Tracks();
    const auto& description = tracks[1].descriptions.front();
    Check(description.codec == CodecId::Unknown && description.framing == PacketFraming::ContainerSample &&
          description.sample_entry == "zzzz" && !description.initialization_data.empty(),
          "MP4 erased the source descriptor of an unknown audio track");
    Take(reader.SelectTracks(std::span(&tracks[1].id, 1)));
    const auto packet = ReadPacket(reader);
    Check(packet && packet->pts && packet->dts && packet->duration, "Unknown audio track lost its original sample time");
    Take(reader.SelectTracks(std::span(&tracks.front().id, 1)));
    const auto point = Take(reader.Seek(tracks.front().id, {0, 1}, SeekDirection::AtOrAfter));
    const auto picture = ReadPacket(reader);
    Check(point && picture && picture->track_id == tracks.front().id, "Unknown audio track blocked video seek");
  }
}

void AudioFormats(const fs::path& directory) {
  const auto fixtures = fs::path(MEDIA_FIXTURES) / "container";
  struct Sample {
    const char* name;
    ContainerFormat format;
    CodecId codec;
    MediaTimestamp duration;
  };
  const std::array samples{
      Sample{"preview-opus.ogg", ContainerFormat::Ogg, CodecId::Opus, {107376, 48000}},
      Sample{"preview-flac.flac", ContainerFormat::Flac, CodecId::Flac, {50142, 44100}},
      Sample{"preview-mp3.mp3", ContainerFormat::Mp3, CodecId::Mp3, {50142, 44100}}};
  for (const auto& sample : samples) {
    const auto file = Path(fixtures / sample.name);
    auto reader = Take(MediaDemuxer::Open(Take(file.OpenRead())));
    Check(reader.Format() == sample.format && reader.Tracks().size() == 1 &&
          reader.Tracks().front().descriptions.front().codec == sample.codec, "Wrong native audio format or codec");
    unsigned count = 0;
    std::optional<ContainerPacket> last;
    while (auto item = ReadPacket(reader)) {
      last = std::move(item);
      Check(last->duration.has_value(), "Native audio frame lost its sample count");
      ++count;
    }
    if (count <= 2 || reader.Duration() != sample.duration) {
      const auto actual = reader.Duration();
      throw std::runtime_error(std::string(sample.name) + " duration differs from the reference (ticks " +
                               (actual ? std::to_string(actual->ticks) : "unknown") + ")");
    }
    auto random = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
    const auto anchor = Take(random.FindSeekPoint(1, {1, 1}));
    Check(anchor && anchor->presentation_time.Compare({1, 1}) <= 0, "Native audio seek has no covered anchor");
    Check(ReadPacket(random).has_value(), "Native audio query consumed the first packet");
    for (auto target : {MediaTimestamp{1, 2}, MediaTimestamp{1, 5}, MediaTimestamp{1, 1}}) {
      const auto found = Take(random.Seek(1, target));
      Check(found && found->presentation_time.Compare(target) <= 0, "Repeated native audio seek has no anchor");
      Check(std::holds_alternative<TrackDecodeStart>(*Take(random.Read())), "Native audio seek lost its track description");
      const auto packet = *ReadPacket(random);
      Check(packet.pts == found->decode_start_pts, "Native audio seek used the wrong decode start");
    }
    auto truncated = Take(file.ReadBytes());
    truncated.pop_back();
    const auto damaged = Path(directory / "truncated-audio");
    Check(damaged.WriteBytes(truncated), "Could not create a truncated audio sample");
    auto broken = Take(MediaDemuxer::Open(Take(damaged.OpenRead())));
    auto result = broken.Read();
    while (result.Succeeded() && result.Value()) result = broken.Read();
    Check(!result.Succeeded() && result.Error().code == ContainerErrorCode::InvalidData,
          "Truncated audio frame was treated as clean EOF");
  }

  const auto opus = Path(fixtures / "webm-opus.webm");
  auto webm = Take(MediaDemuxer::Open(Take(opus.OpenRead())));
  const auto target = Path(directory / "remux.ogg");
  auto ogg = Take(MediaMuxer::Open(Take(target.OpenWrite()), ContainerFormat::Ogg, webm.Tracks()));
  std::vector<ContainerPacket> expected;
  while (auto item = ReadPacket(webm)) {
    auto packet = *item;
    Check(!Take(ogg.TryWrite(packet)), "Single-track Ogg requested more input tracks");
    expected.push_back(std::move(packet));
  }
  Take(ogg.Finish());
  auto reopened = Take(MediaDemuxer::Open(Take(target.OpenRead())));
  Check(reopened.Tracks().front().descriptions.front().initialization_data == webm.Tracks().front().descriptions.front().initialization_data,
        "OpusHead changed during remux");
  const auto reverse = Path(directory / "remux.webm");
  auto back = Take(MediaMuxer::Open(Take(reverse.OpenWrite()), ContainerFormat::WebM, reopened.Tracks()));
  std::size_t index = 0;
  while (auto item = ReadPacket(reopened)) {
    const auto packet = *item;
    Check(index < expected.size() && packet.duration == expected[index].duration &&
          packet.discard_padding == expected[index].discard_padding &&
          std::ranges::equal(packet.data.AsBytes(), expected[index].data.AsBytes()),
          "WebM to Ogg remux changed Opus packets or tail trim");
    Check(!Take(back.TryWrite(packet)), "Single-track WebM requested more input tracks");
    ++index;
  }
  Take(back.Finish());
  Check(index == expected.size(), "WebM to Ogg remux lost packets");
  auto roundtrip = Take(MediaDemuxer::Open(Take(reverse.OpenRead())));
  index = 0;
  while (auto item = ReadPacket(roundtrip)) {
    const auto packet = *item;
    Check(index < expected.size() && packet.duration == expected[index].duration &&
          packet.discard_padding == expected[index].discard_padding &&
          std::ranges::equal(packet.data.AsBytes(), expected[index].data.AsBytes()),
          "Ogg to WebM remux changed Opus packets or tail trim");
    ++index;
  }
  Check(index == expected.size(), "Ogg to WebM remux lost packets");

  auto links = Take(Path(fixtures / "preview-opus.ogg").ReadBytes());
  const auto next_link = Take(target.ReadBytes());
  Check(!std::ranges::equal(std::span(links).subspan(14, 4), std::span(next_link).subspan(14, 4)),
        "Chained Ogg fixture must use distinct stream serial numbers");
  const auto second_offset = links.size();
  links.insert(links.end(), next_link.begin(), next_link.end());
  const auto third_offset = links.size();
  const auto third = Path(fixtures / "opus-link.ogg");
  const auto last_link = Take(third.ReadBytes());
  links.insert(links.end(), last_link.begin(), last_link.end());
  const auto chained = Path(directory / "chained.ogg");
  Check(chained.WriteBytes(links), "Could not write chained Ogg input");
  const auto boundary = MediaTimestamp{107376, 48000};
  const auto second_duration = reopened.Duration()->Rescale(48000)->ticks;
  const MediaTimestamp last_boundary{boundary.ticks + second_duration, 48000};
  auto last = Take(MediaDemuxer::Open(Take(third.OpenRandomAccess())));
  Take(last.FindSeekPoint(1, {0, 1}));
  const auto last_duration = last.Duration()->Rescale(48000)->ticks;
  const auto first_config = Take(MediaDemuxer::Open(Take(chained.OpenRead()))).Tracks().front().descriptions.front().initialization_data;
  const auto second_config = reopened.Tracks().front().descriptions.front().initialization_data;
  for (const bool random : {false, true}) {
    auto reader = random ? Take(MediaDemuxer::Open(Take(chained.OpenRandomAccess())))
                         : Take(MediaDemuxer::Open(Take(chained.OpenRead())));
    const std::array starts{MediaTimestamp{0, 48000}, boundary, last_boundary};
    std::size_t link = 0;
    while (auto item = Take(reader.Read())) {
      const auto* event = std::get_if<TrackDecodeStart>(&*item);
      if (!event) continue;
      Check(link < starts.size(), "Chained Ogg emitted an extra decode start");
      const auto start = starts[link];
      const auto index = link == 1 ? 2u : 1u;
      const auto description = reader.Tracks().front().descriptions.at(index - 1);
      const auto pre_skip = (std::to_integer<unsigned>(description.initialization_data[10]) |
                             std::to_integer<unsigned>(description.initialization_data[11]) << 8);
      Check(event->track_id == 1 && event->sample_description_index == index && event->first_audible_pts == start &&
            description.initialization_data == (link == 1 ? second_config : first_config),
            "Chained Ogg lost the absolute start or stable configuration of a link");
      const auto first = std::get<ContainerPacket>(*Take(reader.Read()));
      Check(first.pts == MediaTimestamp{start.ticks - pre_skip, 48000}, "Ogg link lost its raw first packet time");
      ++link;
    }
    Check(link == starts.size() && reader.Tracks().front().descriptions.size() == 2 &&
          reader.Duration() == MediaTimestamp{last_boundary.ticks + last_duration, 48000},
          "Chained Ogg did not expose all links on one presentation timeline");
  }
  auto indexed = Take(MediaDemuxer::Open(Take(chained.OpenRandomAccess())));
  const auto next = Take(indexed.FindSeekPoint(1, boundary));
  Check(next && next->byte_offset >= second_offset && next->byte_offset < third_offset &&
        indexed.Tracks().front().descriptions.front().initialization_data == first_config,
        "Ogg link index query changed the original description");
  Check(ReadPacket(indexed).has_value(), "Ogg index query moved the read cursor");
  for (const auto start : {MediaTimestamp{0, 48000}, boundary, last_boundary}) {
    for (const auto direction : {SeekDirection::AtOrBefore, SeekDirection::AtOrAfter}) {
      const auto point = Take(indexed.FindSeekPoint(1, start, direction));
      Check(point && point->presentation_time == start && point->decode_start_pts.Compare(start) < 0,
            "Ogg seek confused a link's audible start with its pre-skip packets");
    }
  }
  for (auto target : {boundary, MediaTimestamp{1, 1}, last_boundary, MediaTimestamp{3, 1}, boundary}) {
    const auto point = Take(indexed.Seek(1, target));
    const bool final_link = target.Compare(last_boundary) >= 0;
    const bool second = !final_link && target.Compare(boundary) >= 0;
    const auto offset = final_link ? third_offset : second ? second_offset : 0;
    const auto limit = final_link ? links.size() : second ? third_offset : second_offset;
    Check(point && point->byte_offset >= offset && point->byte_offset < limit, "Ogg seek landed in the wrong link");
    const auto start = std::get<TrackDecodeStart>(*Take(indexed.Read()));
    const auto description = indexed.Tracks().front().descriptions.at(start.sample_description_index - 1);
    const auto packet = std::get<ContainerPacket>(*Take(indexed.Read()));
    Check(start.first_audible_pts == (final_link ? last_boundary : second ? boundary : MediaTimestamp{0, 48000}) &&
          description.initialization_data == (second ? second_config : first_config) &&
          packet.pts == point->decode_start_pts, "Ogg seek replayed the wrong link or preroll");
  }

  for (const auto format : {ContainerFormat::Flac, ContainerFormat::Mp3}) {
    const bool flac = format == ContainerFormat::Flac;
    const auto input = Path(fixtures / (flac ? "tagged-flac.flac" : "tagged-mp3.mp3"));
    const auto copy = Path(directory / (flac ? "copy.flac" : "copy.mp3"));
    auto audio = Take(MediaDemuxer::Open(Take(input.OpenRandomAccess())));
    const auto track = audio.Tracks().front();
    const auto& tags = audio.AudioMetadata();
    Check(tags && tags->title == "试听 Café" && tags->artist == "Lib-Media" && tags->album == "Audio Fixtures" &&
          tags->track_number == "2/12" && tags->cover && tags->cover->mime_type == "image/png",
          "Audio tags or front cover were not exposed");
    Check(Take(MediaMuxer::ValidateOutput(format, audio.Tracks())) == MediaMuxer::OutputRequirement::RandomWrite,
          "Native audio copy must request random writes");
    auto mux = Take(MediaMuxer::Open(Output(directory / (flac ? "copy.flac" : "copy.mp3")), format, audio.Tracks(),
        {.audio_metadata = tags}));
    std::vector<ContainerPacket> packets;
    while (auto item = ReadPacket(audio)) {
      packets.push_back(std::move(*item));
      Check(!Take(mux.TryWrite(packets.back())), "Single-track audio output requested another packet");
    }
    Take(mux.Finish());
    auto readback = Take(MediaDemuxer::Open(Take(copy.OpenRandomAccess())));
    const auto& metadata = readback.AudioMetadata();
    Check(readback.Duration() == audio.Duration() && metadata && metadata->title == tags->title &&
          metadata->artist == tags->artist && metadata->album == tags->album && metadata->cover &&
          std::ranges::equal(metadata->cover->data.AsBytes(), tags->cover->data.AsBytes()), "Audio copy lost metadata or trim");
    for (const auto& packet : packets) Compare(*ReadPacket(readback), packet);
    Check(!Take(readback.Read()), "Audio copy added an access unit");
    for (const auto target : {MediaTimestamp{1, 1}, MediaTimestamp{1, 5}, MediaTimestamp{4, 5}}) {
      const auto point = Take(readback.Seek(1, target));
      Check(point && point->presentation_time.Compare(target) <= 0 && std::holds_alternative<TrackDecodeStart>(*Take(readback.Read())),
            "Audio copy could not seek to a covered packet");
      Check(ReadPacket(readback)->pts == point->decode_start_pts,
            "Audio copy seek landed at the wrong packet");
    }
  }
}

void EmptyM4aMetadata(const fs::path& directory) {
  using huxerui::media::detail::Number, huxerui::media::detail::SetU32, huxerui::media::detail::Tag;
  const auto input = Path(fs::path(MEDIA_FIXTURES) / "container" / "tagged-aac.m4a");
  const auto original = Take(input.ReadBytes());
  for (const std::string_view tag : {"udta", "ilst"}) {
    auto bytes = original;
    const auto name = std::as_bytes(std::span(tag.data(), tag.size()));
    const auto found = std::ranges::search(bytes, name);
    Check(!found.empty() && found.begin() - bytes.begin() >= 4, "Fixture is missing a metadata box");
    const auto box = static_cast<std::size_t>(found.begin() - bytes.begin()) - 4;
    const auto size = Number<std::uint32_t>(bytes, box);
    Check(size >= 16 && size <= bytes.size() - box, "Fixture metadata box is too small");
    // Preserve the file offsets by replacing the payload with a sibling free box.
    SetU32(bytes, box, 8);
    SetU32(bytes, box + 8, size - 8);
    SetU32(bytes, box + 12, Tag("free"));
    const auto output = Path(directory / ("empty-" + std::string(tag) + ".m4a"));
    Check(output.WriteBytes(bytes), "Could not stage empty M4A metadata");
    auto reader = Take(MediaDemuxer::Open(Take(output.OpenRandomAccess())));
    const auto& track = reader.Tracks().front();
    Check(track.descriptions.front().codec == CodecId::Aac && !reader.AudioMetadata() &&
          reader.PresentationRange(track.id) == MediaPresentationRange{{0, 1}, {52800, 48000}},
          "Empty optional M4A metadata affected the audio track");
    unsigned count = 0;
    while (ReadPacket(reader)) ++count;
    Check(count == 53, "Empty optional M4A metadata affected the audio packets");
  }
}

void M4a(const fs::path& directory) {
  const auto fixtures = fs::path(MEDIA_FIXTURES) / "container";
  for (const auto codec : {CodecId::Aac, CodecId::Alac}) {
    const bool aac = codec == CodecId::Aac;
    const auto input = Path(fixtures / (aac ? "tagged-aac.m4a" : "tagged-alac.m4a"));
    const auto output = Path(directory / (aac ? "copy-aac.m4a" : "copy-alac.m4a"));
    auto reader = Take(MediaDemuxer::Open(Take(input.OpenRandomAccess())));
    const auto track = reader.Tracks().front();
    const std::uint32_t rate = aac ? 48000 : 96000;
    const std::int64_t samples = aac ? 52800 : 10560;
    const MediaPresentationRange range{{0, 1}, {samples, rate}};
    Check(reader.Format() == ContainerFormat::Mp4 && reader.Tracks().size() == 1 &&
        track.descriptions.front().codec == codec && track.descriptions.front().sample_rate == rate && track.descriptions.front().channel_count == 2 &&
        reader.PresentationRange(track.id) == range, "Wrong M4A coding or effective presentation range");
    Check(!aac || (!track.edits.empty() && track.edits.back().media_start == MediaTimestamp{1024, rate}),
          "Wrong M4A encoder priming");
    const auto& tags = reader.AudioMetadata();
    Check(tags && tags->title == "试听 Café" && tags->artist == "Lib-Media" && tags->album == "Audio Fixtures" &&
        tags->track_number == "2/12" && tags->genre == "Test" && tags->date == "2026" &&
        tags->cover && tags->cover->mime_type == "image/png", "Wrong M4A tags or cover");
    auto mux = Take(MediaMuxer::Open(Take(output.OpenRandomAccess(FileAccessMode::ReadWrite, FileOpenMode::CreateNew)),
        ContainerFormat::Mp4, reader.Tracks(), {.layout = ContainerLayout::FastStart, .audio_metadata = tags}));
    std::vector<ContainerPacket> packets;
    while (auto item = ReadPacket(reader)) {
      packets.push_back(std::move(*item));
      Check(!Take(mux.TryWrite(packets.back())), "M4A writer did not accept the packet");
    }
    Check(packets.size() == (aac ? 53 : 3) && packets.back().duration == MediaTimestamp{aac ? 576 : 2368, rate},
        "M4A final packet lost its actual duration");
    Take(mux.Finish());
    auto sequential = Take(MediaDemuxer::Open(Take(output.OpenRead()), ContainerFormat::Mp4));
    const auto copy = sequential.Tracks().front();
    const auto& metadata = sequential.AudioMetadata();
    Check(copy.descriptions.front().codec == codec && copy.descriptions.front().initialization_data == track.descriptions.front().initialization_data &&
        copy.edits == track.edits &&
        sequential.PresentationRange(copy.id) == range, "M4A copy lost format or gapless trim");
    Check(metadata && metadata->title == tags->title && metadata->artist == tags->artist &&
        metadata->album == tags->album && metadata->track_number == tags->track_number &&
        metadata->genre == tags->genre && metadata->date == tags->date && metadata->cover &&
        metadata->cover->mime_type == tags->cover->mime_type &&
        std::ranges::equal(metadata->cover->data.AsBytes(), tags->cover->data.AsBytes()), "M4A copy lost tags or cover bytes");
    for (const auto& packet : packets) Compare(*ReadPacket(sequential), packet);
    Check(!Take(sequential.Read()), "M4A copy added packets");
    auto random = Take(MediaDemuxer::Open(Take(output.OpenRandomAccess())));
    for (const auto ticks : {samples / 2, std::int64_t(0), samples - 1}) {
      const auto point = Take(random.Seek(copy.id, {ticks, rate}));
      Check(point && std::holds_alternative<TrackDecodeStart>(*Take(random.Read())), "M4A copy lost its seek index");
      const auto packet = *ReadPacket(random);
      Check(packet.pts == point->decode_start_pts, "M4A seek landed at the wrong packet");
    }
    if (aac) {
      auto multi = track;
      multi.descriptions.push_back(track.descriptions.front());
      for (auto& packet : std::span(packets).subspan(1)) packet.sample_description_index = 2;
      const auto switched = Path(directory / "tagged-descriptions.m4a");
      auto writer = Take(MediaMuxer::Open(Output(directory / "tagged-descriptions.m4a"), ContainerFormat::Mp4,
          std::span(&multi, 1), {.audio_metadata = tags}));
      for (const auto& packet : packets) Check(!Take(writer.TryWrite(packet)), "M4A configuration write blocked");
      Take(writer.Finish());
      auto tagged = Take(MediaDemuxer::Open(Take(switched.OpenRandomAccess())));
      Check(tagged.Tracks().front().descriptions.size() == 2 && tagged.AudioMetadata() &&
            tagged.AudioMetadata()->title == tags->title, "M4A configuration table lost its file tags");
      Compare(*ReadPacket(tagged), packets.front());
      const auto event = std::get<TrackDecodeStart>(*Take(tagged.Read()));
      Check(event.track_id == track.id && event.sample_description_index == 2 && tagged.AudioMetadata()->cover &&
            std::ranges::equal(tagged.AudioMetadata()->cover->data.AsBytes(), tags->cover->data.AsBytes()),
            "M4A description event changed the file tags");
      for (const auto& packet : std::span(packets).subspan(1))
        Compare(*ReadPacket(tagged), packet);
    }
  }
}

void Mov(const fs::path& destination, bool hevc, ContainerFormat format, bool in_band = false,
         ContainerLayout layout = ContainerLayout::Default) {
  const auto fixture = fs::path(MEDIA_FIXTURES) / "container" /
      (hevc ? "hevc-aac-portrait.mov" : "prores-pcm.mov");
  const auto file = Path(fixture);
  auto wrong_hint = MediaDemuxer::Open(Take(file.OpenRandomAccess()), ContainerFormat::Mp4);
  Check(!wrong_hint.Succeeded() && wrong_hint.Error().code == ContainerErrorCode::UnrecognizedFormat,
        "A QuickTime brand matched an MP4 hint");
  auto input = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess()), ContainerFormat::Mov));
  Check(input.Format() == ContainerFormat::Mov && input.Tracks().size() == (hevc ? 2 : 3), "QuickTime brand or track count differs");

  std::vector<MediaTrack> tracks(input.Tracks().begin(), input.Tracks().end());
  Check(tracks[0].descriptions.front().codec == (hevc ? CodecId::Hevc : CodecId::ProRes) &&
        tracks[0].descriptions.front().sample_entry == (hevc ? "hvc1" : "apcn") &&
        tracks[0].rotation == (hevc ? VideoRotation::Clockwise90 : VideoRotation::None),
        "QuickTime video description differs");
  Check(tracks[1].descriptions.front().codec == (hevc ? CodecId::Aac : CodecId::PcmS24Le), "QuickTime audio coding differs");
  if (!hevc) {
    Check(tracks[2].kind == TrackKind::Data && tracks[2].descriptions.front().sample_entry == "tmcd" &&
          tracks[0].references == std::vector<MediaTrack::Reference>{{"tmcd", tracks[2].id}},
          "QuickTime timecode or its association is missing");
  }
  const auto seek = Take(input.FindSeekPoint(tracks[0].id, {0, 1}));
  Check(seek && seek->kind == SeekPoint::Kind::Independent && seek->presentation_time == MediaTimestamp{0, 1},
        "QuickTime video did not expose an independent first frame");
  std::vector<std::vector<ContainerPacket>> packets(tracks.size());
  std::size_t pcm_bytes = 0;
  while (auto item = ReadPacket(input)) {
    auto packet = *item;
    const auto track = media::detail::PacketTrack(tracks, packet.track_id);
    if (!hevc && track == 1) {
      const auto size = packet.data.AsBytes().size();
      Check(size % 6 == 0 && size > 6 && size <= 16384, "QuickTime PCM did not group aligned frames");
      pcm_bytes += size;
    }
    packets[track].push_back(std::move(packet));
  }
  Check(packets[0].size() == (hevc ? 6 : 4) && !packets[1].empty(), "Wrong QuickTime fixture packet count");
  if (!hevc) {
    Check(pcm_bytes == 4000 * 6, "QuickTime PCM lost sample frames");
    Check(packets[2].size() == 1 && packets[2][0].data.AsBytes().size() == 4, "Wrong QuickTime timecode sample");
  }
  std::vector<std::optional<MediaPresentationRange>> source_ranges;
  for (const auto& track : tracks) source_ranges.push_back(input.PresentationRange(track.id));
  Take(input.Close());

  if (in_band) {
    tracks[0].descriptions.front().sample_entry = "hev1";
    // Repeat the configuration's VPS/SPS/PPS in the first access unit as permitted by hev1.
    const auto& config = tracks[0].descriptions.front().initialization_data;
    const auto read16 = [&](std::size_t offset) {
      return (std::to_integer<unsigned>(config.at(offset)) << 8) | std::to_integer<unsigned>(config.at(offset + 1));
    };
    Check((std::to_integer<unsigned>(config.at(21)) & 3) == 3, "Expected four-byte HEVC NAL lengths");
    Bytes bytes;
    std::size_t offset = 23;
    while (offset < config.size()) {
      const auto type = std::to_integer<unsigned>(config.at(offset)) & 63;
      const auto count = read16(offset + 1);
      offset += 3;
      for (unsigned i = 0; i < count; ++i) {
        const auto length = read16(offset);
        Check(length <= config.size() - offset - 2, "Invalid HEVC fixture NAL length");
        if (type >= 32 && type <= 34) {
          bytes.insert(bytes.end(), 2, std::byte{0});
          bytes.insert(bytes.end(), config.begin() + offset, config.begin() + offset + 2 + length);
        }
        offset += 2 + length;
      }
    }
    Check(!bytes.empty(), "No HEVC parameter sets in the fixture");
    const auto original = packets[0].front().data.AsBytes();
    bytes.insert(bytes.end(), original.begin(), original.end());
    packets[0].front().data = BytesRef(std::move(bytes));
  }

  const bool fragmented = layout == ContainerLayout::Fragmented;
  if (fragmented) {
    for (auto& track : tracks) {
      track.priming_samples.reset();
      track.padding_samples.reset();
      track.edits.clear();
    }
    for (auto& group : packets) {
      for (auto& packet : group) {
        packet.pts->ticks += packet.pts->timescale;
        packet.dts->ticks += packet.dts->timescale;
      }
    }
  }
  auto output = fragmented
      ? Take(MediaMuxer::Open(Take(Path(destination).OpenWrite()), format, tracks, {.layout = layout}))
      : Take(MediaMuxer::Open(Output(destination), format, tracks));
  if (hevc && format == ContainerFormat::Mov) {
    auto packet = packets[0].front();
    const auto picture = packet.data.AsBytes();
    Bytes combined(picture.begin(), picture.end());
    combined.insert(combined.end(), picture.begin(), picture.end());
    packet.data = BytesRef(std::move(combined));
    const auto rejected = output.TryWrite(packet);
    Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::InvalidArgument,
          "Mux accepted two HEVC pictures as one sample");
  }
  std::vector<std::size_t> cursor(tracks.size());
  std::size_t total = 0;
  for (const auto& group : packets) total += group.size();
  std::size_t track = 0;
  for (std::size_t remaining = total, attempts = 0; remaining;) {
    Check(++attempts <= 2 * total, "QuickTime remux did not make progress");
    const auto need = Take(output.TryWrite(packets[track][cursor[track]]));
    if (need) {
      track = media::detail::PacketTrack(tracks, *need);
      Check(cursor[track] < packets[track].size(), "QuickTime remux requested an ended track");
    } else {
      --remaining;
      if (++cursor[track] == packets[track].size()) {
        Take(output.EndTrack(tracks[track].id));
        if (remaining) {
          do { track = (track + 1) % tracks.size(); } while (cursor[track] == packets[track].size());
        }
      }
    }
  }
  Take(output.Finish());

  auto result = fragmented
      ? Take(MediaDemuxer::Open(Take(Path(destination).OpenRead()), format))
      : Take(MediaDemuxer::Open(Take(Path(destination).OpenRandomAccess()), format));
  Check(result.Format() == format && result.Layout() == layout && result.Tracks().size() == tracks.size() &&
        result.Tracks()[0].descriptions.front().sample_entry == tracks[0].descriptions.front().sample_entry &&
        result.Tracks()[0].rotation == tracks[0].rotation &&
        result.Tracks()[0].descriptions.front().pixel_aspect_ratio == tracks[0].descriptions.front().pixel_aspect_ratio &&
        result.Tracks()[0].descriptions.front().video_extensions == tracks[0].descriptions.front().video_extensions &&
        result.Tracks()[0].descriptions.front().initialization_data == tracks[0].descriptions.front().initialization_data &&
        result.Tracks()[1].descriptions.front().codec == tracks[1].descriptions.front().codec && result.Tracks()[1].descriptions.front().channel_count == tracks[1].descriptions.front().channel_count,
        "Remuxed video or audio description differs");
  if (!fragmented) {
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      Check(result.Tracks()[i].edits == tracks[i].edits &&
            result.Tracks()[i].references == tracks[i].references &&
            result.Tracks()[i].descriptions.front().initialization_data == tracks[i].descriptions.front().initialization_data &&
            result.PresentationRange(tracks[i].id) == source_ranges[i],
            "QuickTime remux changed the track edit or effective presentation range");
    }
  }
  std::ranges::fill(cursor, 0);
  while (auto item = ReadPacket(result)) {
    const auto& packet = *item;
    const auto index = media::detail::PacketTrack(tracks, packet.track_id);
    Check(cursor[index] < packets[index].size(), "Unexpected remuxed packet");
    Compare(packet, packets[index][cursor[index]++]);
  }
  for (std::size_t i = 0; i < tracks.size(); ++i)
    Check(cursor[i] == packets[i].size(), "QuickTime remux lost packets");
  if (fragmented) return;
  const auto point = Take(result.Seek(tracks[0].id, {0, 1}));
  Check(point && point->kind == (in_band ? SeekPoint::Kind::SyncMarked : SeekPoint::Kind::Independent),
        "Remuxed video seek evidence differs");
  Check(std::get<TrackDecodeStart>(*Take(result.Read())).track_id == tracks[0].id &&
        result.Tracks().front().rotation == tracks[0].rotation,
        "Seek did not deliver the remuxed rotation");
  Compare(*ReadPacket(result), packets[0].front());
}

void QuickTimeMetadata(const fs::path& path) {
  const auto fixture = Path(fs::path(MEDIA_FIXTURES) / "container" / "preview-hevc-metadata.mov");
  auto source = Take(MediaDemuxer::Open(Take(fixture.OpenRandomAccess()), ContainerFormat::Mov));
  const std::vector tracks(source.Tracks().begin(), source.Tracks().end());
  Check(tracks.size() == 2 && tracks[0].descriptions.front().codec == CodecId::Hevc && tracks[0].rotation == VideoRotation::Clockwise90 &&
        tracks[1].kind == TrackKind::Data && tracks[1].descriptions.front().sample_entry == "mebx" &&
        tracks[1].references == std::vector<MediaTrack::Reference>{{"cdsc", tracks[0].id}},
        "AVAssetWriter timed metadata description differs");
  const auto unsupported = MediaMuxer::ValidateOutput(ContainerFormat::Mp4, tracks);
  Check(!unsupported.Succeeded() && unsupported.Error().code == ContainerErrorCode::Unsupported,
        "MP4 output silently dropped a QuickTime track association");
  Take(source.SelectTracks(std::span(&tracks[1].id, 1)));
  const auto metadata = *ReadPacket(source);
  Check(!Take(source.Read()) && metadata.data.AsBytes().size() == 10, "Unexpected timed metadata packet");

  auto mux = Take(MediaMuxer::Open(Output(path), ContainerFormat::Mov, tracks));
  Check(!Take(mux.TryWrite(metadata)), "Timed metadata write did not accept the sample");
  Take(mux.EndTrack(tracks[1].id));
  auto video = Take(MediaDemuxer::Open(Take(fixture.OpenRandomAccess())));
  Take(video.SelectTracks(std::span(&tracks[0].id, 1)));
  std::vector<ContainerPacket> expected;
  while (auto item = Take(video.Read())) {
    if (const auto* packet = std::get_if<ContainerPacket>(&*item)) {
      Check(!Take(mux.TryWrite(*packet)), "QuickTime video write blocked");
      expected.push_back(*packet);
    }
  }
  Take(mux.Finish());
  auto copied = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
  Check(copied.Tracks().size() == 2 && copied.Tracks()[0].rotation == tracks[0].rotation &&
        copied.Tracks()[0].descriptions.front().video_extensions == tracks[0].descriptions.front().video_extensions &&
        copied.Tracks()[1].references == tracks[1].references &&
        copied.Tracks()[1].descriptions.front().initialization_data == tracks[1].descriptions.front().initialization_data,
        "MOV copy changed timed metadata or the video description");
  std::size_t pictures = 0, metadata_samples = 0;
  while (auto item = ReadPacket(copied)) {
    const auto& packet = *item;
    if (packet.track_id == tracks[1].id) {
      Compare(packet, metadata);
      ++metadata_samples;
    } else {
      Compare(packet, expected.at(pictures++));
    }
  }
  Check(pictures == expected.size() && metadata_samples == 1, "MOV copy lost media or metadata samples");
}

void WriteEbmlPackets(MediaMuxer& output, std::span<const MediaTrack> tracks,
                      const std::vector<std::vector<ContainerPacket>>& packets) {
  std::vector<std::size_t> cursor(tracks.size());
  std::size_t track = 0;
  for (std::size_t attempts = 0; track < tracks.size();) {
    Check(++attempts < 1000, "Matroska or WebM mux did not make progress");
    const auto need = Take(output.TryWrite(packets[track][cursor[track]]));
    if (need) {
      Check(*need > 0 && *need <= tracks.size() && cursor[*need - 1] < packets[*need - 1].size(),
            "Matroska mux requested a completed track");
      track = *need - 1;
    } else if (++cursor[track] == packets[track].size()) {
      Take(output.EndTrack(tracks[track].id));
      track = 0;
      while (track < tracks.size() && cursor[track] == packets[track].size()) ++track;
    }
  }
  Take(output.Finish());
}

void EbmlRoundTrip(const fs::path& destination, std::string_view fixture, ContainerFormat format,
                   CodecId video_codec = CodecId::Unknown) {
  namespace ebml = huxerui::media::detail::ebml;
  const auto source = Path(fs::path(MEDIA_FIXTURES) / "container" / fixture);
  auto input = Take(MediaDemuxer::Open(Take(source.OpenRandomAccess()), format));
  std::vector<MediaTrack> tracks(input.Tracks().begin(), input.Tracks().end());
  const MediaMuxerOptions options{.ebml_timestamp_scale = input.EbmlTimestampScale()};
  const bool audio_only = video_codec == CodecId::Unknown;
  const bool webm = format == ContainerFormat::WebM;
  Check(input.Format() == format && tracks.size() == (audio_only ? 1u : 2u), "Wrong Matroska or WebM track count");
  Check(tracks.front().descriptions.front().codec == (audio_only ? CodecId::Opus : video_codec) &&
        tracks.back().descriptions.front().codec == (webm ? CodecId::Opus : CodecId::Aac), "Wrong Matroska or WebM codec mapping");
  if (video_codec == CodecId::Vp8) {
    Check(tracks.front().descriptions.front().initialization_data.empty(), "WebM VP8 unexpectedly reported codec private data");
    auto invalid = tracks;
    invalid.front().descriptions.front().initialization_data.push_back(std::byte{0});
    const auto result = MediaMuxer::ValidateOutput(format, invalid);
    Check(!result.Succeeded() && result.Error().code == ContainerErrorCode::InvalidArgument,
          "WebM VP8 accepted codec private data");
  }
  if (webm) {
    Check(tracks.back().seek_preroll == MediaTimestamp{80, 1000} &&
          tracks.back().priming_samples == 312, "Opus seek preroll or pre-skip differs");
  }
  const auto time = MediaTimestamp{audio_only ? 4500 : 450, 1000};
  const auto external_point = Take(input.FindSeekPoint(tracks.front().id, time));
  Check(external_point && external_point->byte_offset, "Independent fixture Cues did not resolve a Block");
  if (audio_only) {
    Check(external_point->kind == SeekPoint::Kind::NeedsPreroll &&
          external_point->decode_start_pts.Compare(external_point->presentation_time) < 0, "Opus Cues did not resolve earlier preroll");
  }

  std::vector<std::vector<ContainerPacket>> packets(tracks.size());
  bool positive_padding = false;
  while (auto item = ReadPacket(input)) {
    auto packet = *item;
    Check(packet.pts && !packet.dts, "Matroska Block did not preserve PTS or fabricated DTS");
    positive_padding |= packet.discard_padding && packet.discard_padding->ticks > 0;
    Check(packet.track_id > 0 && packet.track_id <= tracks.size(), "Unexpected Matroska track identity");
    packets[packet.track_id - 1].push_back(std::move(packet));
  }
  if (webm) Check(positive_padding, "Opus end trim was lost");
  if (!webm) {
    const auto& video = packets.front();
    Check(std::adjacent_find(video.begin(), video.end(), [](const auto& a, const auto& b) {
      return a.pts->Compare(*b.pts) > 0;
    }) != video.end(), "Matroska fixture did not preserve decode order with B pictures");
  }
  if (audio_only) {
    for (const auto milliseconds : {500, 4500, 180, 3200}) {
      const auto point = Take(input.Seek(tracks.front().id, {milliseconds, 1000}));
      Check(point.has_value(), "Repeated WebM seek lost its preroll anchor");
      Check(std::holds_alternative<TrackDecodeStart>(*Take(input.Read())), "WebM seek lost its description");
      Check(ReadPacket(input)->pts == point->decode_start_pts,
            "Repeated WebM seek started in the wrong Cluster");
    }
  }
  Take(input.Close());

  Check(Take(MediaMuxer::ValidateOutput(format, tracks)) == MediaMuxer::OutputRequirement::SequentialWrite,
        "Matroska or WebM unexpectedly requires backpatching");
  auto output = Take(MediaMuxer::Open(Take(Path(destination).OpenWrite()), format, tracks, options));
  if (audio_only) {
    auto legacy = Take(MediaMuxer::Open(Take(Path(destination.string() + ".coarse").OpenWrite()), format, tracks,
        {.ebml_timestamp_scale = std::chrono::milliseconds(1)}));
    auto short_packet = packets.front().front();
    short_packet.duration = MediaTimestamp{10, 1000};
    short_packet.discard_padding = MediaTimestamp{15, 1000};
    auto rejected = legacy.TryWrite(short_packet);
    Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::InvalidArgument,
          "WebM accepted trim exceeding an explicit packet duration");
    short_packet.duration = MediaTimestamp{104, 10000};
    short_packet.discard_padding = MediaTimestamp{102, 10000};
    rejected = legacy.TryWrite(short_packet);
    Check(!rejected.Succeeded() && rejected.Error().code == ContainerErrorCode::Unsupported,
          "WebM accepted trim exceeding the serialized BlockDuration");
    packets.front().front().discard_padding = MediaTimestamp{0, 1};
  }
  WriteEbmlPackets(output, tracks, packets);

  auto readback = Take(MediaDemuxer::Open(Take(Path(destination).OpenRead()), format));
  Check(readback.Tracks().size() == tracks.size() &&
        readback.Tracks().front().descriptions.front().codec == tracks.front().descriptions.front().codec &&
        readback.Tracks().front().descriptions.front().initialization_data == tracks.front().descriptions.front().initialization_data,
        "Matroska or WebM output lost a track or changed its codec mapping");
  std::vector<std::size_t> cursor(tracks.size());
  while (auto item = ReadPacket(readback)) {
    const auto& packet = *item;
    const auto index = packet.track_id - 1;
    Check(index < tracks.size() && cursor[index] < packets[index].size(), "Unexpected remuxed Matroska packet");
    const auto& expected = packets[index][cursor[index]++];
    Check(packet.pts && std::abs(ebml::ToNs(*packet.pts) - ebml::ToNs(*expected.pts)) <= 500000 &&
          !packet.dts && packet.sync_sample == expected.sync_sample && packet.discard_padding == expected.discard_padding &&
          std::ranges::equal(packet.data.AsBytes(), expected.data.AsBytes()), "Matroska packet differs after remux");
    if (expected.duration) {
      Check(packet.duration && std::abs(ebml::ToNs(*packet.duration) - ebml::ToNs(*expected.duration)) <= 1000000,
            "Matroska Block duration exceeded the output grid error");
    }
  }
  for (std::size_t i = 0; i < cursor.size(); ++i) Check(cursor[i] == packets[i].size(), "Matroska remux lost packets");
  auto seekable = Take(MediaDemuxer::Open(Take(Path(destination).OpenRandomAccess()), format));
  Take(seekable.SelectTracks(std::span(&tracks.front().id, 1)));
  const auto point = Take(seekable.Seek(tracks.front().id, time));
  Check(point && point->byte_offset, "Tail Cues did not resolve a Block");
  const auto expected = point->decode_start_pts;
  Check(!audio_only || (point->kind == SeekPoint::Kind::NeedsPreroll && expected.Compare(point->presentation_time) < 0),
        "Matroska Seek did not preserve the decode start");
  Check(std::get<TrackDecodeStart>(*Take(seekable.Read())).track_id == tracks.front().id, "Matroska Seek did not replay track description");
  Check(ReadPacket(seekable)->pts == expected, "Matroska Seek landed at the wrong Block");
}

void EbmlWithoutCues(const File& file) {
  const auto bytes = Take(file.ReadBytes());
  constexpr std::array cues{std::byte{0x1c}, std::byte{0x53}, std::byte{0xbb}, std::byte{0x6b}};
  Check(std::ranges::search(bytes, cues).empty(), "The scan fixture contains Cues");
  auto sequential = Take(MediaDemuxer::Open(Take(file.OpenRead())));
  const auto tracks = sequential.Tracks();
  const auto video = tracks[0].id, audio = tracks[1].id;
  Check(tracks[0].descriptions.front().codec == CodecId::Vp9 && tracks[1].descriptions.front().codec == CodecId::Opus,
        "The WebM scan fixture lost VP9 or Opus");
  const auto unavailable = sequential.FindSeekPoint(video, {1, 1});
  Check(!unavailable.Succeeded() && unavailable.Error().code == ContainerErrorCode::IndexUnavailable,
        "Sequential WebM unexpectedly has a random-access index");
  const auto first_start = std::get<TrackDecodeStart>(*Take(sequential.Read()));
  const auto first_packet = std::get<ContainerPacket>(*Take(sequential.Read()));
  Check(first_start.track_id == audio && first_start.first_audible_pts == MediaTimestamp{0, 1},
        "WebM did not report the original audible start");
  std::vector<ContainerPacket> packets{first_packet};
  while (auto packet = ReadPacket(sequential)) packets.push_back(std::move(*packet));
  const auto tail = std::find_if(packets.rbegin(), packets.rend(), [&](const auto& packet) { return packet.track_id == audio; });
  Check(tail != packets.rend() && tail->duration == MediaTimestamp{20, 1000} &&
        tail->discard_padding == MediaTimestamp{648, 48000}, "WebM lost coded duration or applied the Opus tail trim twice");

  auto random = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  Check(std::get<TrackDecodeStart>(*Take(random.Read())).track_id == audio, "WebM lost its initial Opus decode start");
  const auto forward = Take(random.FindSeekPoint(video, {4, 5}, SeekDirection::AtOrAfter));
  Check(forward && forward->presentation_time.Compare({4, 5}) >= 0, "WebM scan did not find a later sync point");
  Compare(std::get<ContainerPacket>(*Take(random.Read())), first_packet);
  for (const auto time : {1100, 180, 780, 1400}) {
    const MediaTimestamp target{time, 1000};
    const auto point = Take(random.Seek(video, target));
    Check(point && point->kind == SeekPoint::Kind::SyncMarked && point->presentation_time.Compare(target) <= 0 &&
          point->presentation_time == point->decode_start_pts, "WebM scan missed the requested video anchor");
    std::optional<MediaTimestamp> first_video, first_audio;
    while (!(first_video && first_audio)) {
      const auto item = Take(random.Read());
      Check(item.has_value(), "WebM seek did not start both selected tracks");
      const auto* start = std::get_if<TrackDecodeStart>(&*item);
      if (!start) continue;
      const auto packet = std::get<ContainerPacket>(*Take(random.Read()));
      Check(packet.track_id == start->track_id && packet.sample_description_index == start->sample_description_index,
            "WebM decode start did not precede its packet");
      const auto original = std::ranges::find_if(packets, [&](const auto& expected) {
        return expected.track_id == packet.track_id && expected.pts == packet.pts;
      });
      Check(original != packets.end(), "WebM seek did not return an original packet");
      Compare(packet, *original);
      if (start->track_id == video) {
        first_video = packet.pts;
        Check(packet.sync_sample == true, "WebM seek started video on a dependent frame");
      } else {
        Check(!first_video && start->first_audible_pts == first_start.first_audible_pts,
              "WebM seek lost the earlier audio or changed its absolute audible start");
        first_audio = packet.pts;
      }
    }
    const auto anchor = point->decode_start_pts.Rescale(1000000000)->ticks;
    Check(first_video == point->decode_start_pts &&
          (*first_audio == *first_packet.pts || first_audio->Compare({anchor - 80000000, 1000000000}) <= 0),
          "WebM seek did not supply the video anchor and Opus preroll");
  }
  Take(random.SelectTracks(std::span(&audio, 1)));
  for (const auto direction : {SeekDirection::AtOrBefore, SeekDirection::AtOrAfter}) {
    const auto anchor = Take(random.Seek(audio, {0, 1}, direction));
    Check(anchor && anchor->presentation_time == MediaTimestamp{0, 1} && anchor->decode_start_pts == first_packet.pts,
          "WebM Opus seek confused the audible start with its codec delay");
    const auto start = std::get<TrackDecodeStart>(*Take(random.Read()));
    Check(start.first_audible_pts == MediaTimestamp{0, 1} &&
          std::get<ContainerPacket>(*Take(random.Read())).pts == first_packet.pts,
          "WebM Opus seek lost the first packet or its audible start");
  }
}

void PreciseVpxCopy(const fs::path& directory, std::string_view codec) {
  using namespace huxerui::media::detail::ebml;
  const auto name = std::string(codec) + "-opus";
  const auto fixture = Path(fs::path(MEDIA_FIXTURES) / "container" / ("webm-" + name + ".webm"));
  auto source = Take(MediaDemuxer::Open(Take(fixture.OpenRead())));
  std::vector<MediaTrack> tracks(source.Tracks().begin(), source.Tracks().end());
  MediaMuxerOptions options{.ebml_timestamp_scale = std::chrono::nanoseconds{1}};
  std::vector<std::vector<ContainerPacket>> packets(tracks.size());
  while (auto packet = ReadPacket(source)) {
    packet->pts = MediaTimestamp{ToNs(*packet->pts) + 123457, Nanoseconds};
    packets.at(packet->track_id - 1).push_back(std::move(*packet));
  }
  auto& first_video = packets.front().front();
  first_video.duration = MediaTimestamp{23456789, Nanoseconds};
  for (const auto [format, suffix] : {std::pair{ContainerFormat::WebM, ".precise.webm"},
                                    {ContainerFormat::Matroska, ".precise.mkv"},
                                    {ContainerFormat::WebM, ".copied.webm"}}) {
    const auto file = Path(directory / (name + suffix));
    auto writer = Take(MediaMuxer::Open(Take(file.OpenWrite()), format, tracks, options));
    WriteEbmlPackets(writer, tracks, packets);
    auto reopened = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess()), format));
    tracks.assign(reopened.Tracks().begin(), reopened.Tracks().end());
    Check(reopened.EbmlTimestampScale() == options.ebml_timestamp_scale &&
          !tracks.front().timescale && !tracks.back().timescale, "EBML readback confused the Segment and track clocks");
    options.ebml_timestamp_scale = reopened.EbmlTimestampScale();
    const auto anchor = Take(reopened.FindSeekPoint(first_video.track_id, *first_video.pts));
    Check(anchor && anchor->presentation_time == first_video.pts, "Cues rounded the precise sync time");
    std::vector<std::size_t> cursor(tracks.size());
    while (auto packet = ReadPacket(reopened)) {
      const auto track = packet->track_id - 1;
      const auto& original = packets.at(track).at(cursor.at(track)++);
      Compare(*packet, original);
      Check(packet->discard_padding == original.discard_padding, "EBML copy changed packet trim on the precise clock");
    }
    for (std::size_t i = 0; i < cursor.size(); ++i)
      Check(cursor[i] == packets[i].size(), "EBML copy lost packets on the precise clock");
  }
}

void MatroskaClockSeparation(const fs::path& directory) {
  using huxerui::media::detail::ebml::Nanoseconds;
  auto video = Fixture(false, false);
  video.track.default_duration = MediaTimestamp{33333333, Nanoseconds};
  for (const auto tick : {1000000, 1001}) {
    const auto name = std::to_string(tick);
    const auto path = directory / ("negative-" + name + ".mkv");
    auto sample = video.packets.front();
    sample.pts = MediaTimestamp{-2 * tick, Nanoseconds};
    sample.dts.reset();
    sample.duration = video.track.default_duration;
    auto writer = Take(MediaMuxer::Open(Output(path), ContainerFormat::Matroska, std::span(&video.track, 1),
                                      {.ebml_timestamp_scale = std::chrono::nanoseconds{tick}}));
    Check(!Take(writer.TryWrite(sample)), "Matroska rejected a single video packet");
    Take(writer.Finish());
    auto reader = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
    const auto scale = reader.EbmlTimestampScale();
    Check(scale == std::chrono::nanoseconds{tick} && !reader.Tracks().front().timescale &&
          reader.Tracks().front().default_duration == sample.duration, "Matroska mixed packet duration and Segment ticks");
    const auto packet = ReadPacket(reader).value();
    Compare(packet, sample);
    const auto copied_path = directory / ("negative-copy-" + name + ".mkv");
    auto copy = Take(MediaMuxer::Open(Output(copied_path), ContainerFormat::Matroska, reader.Tracks(),
                                    {.ebml_timestamp_scale = scale}));
    Check(!Take(copy.TryWrite(packet)), "Matroska could not copy its negative packet PTS");
    Take(copy.Finish());
    auto reopened = Take(MediaDemuxer::Open(Take(Path(copied_path).OpenRead())));
    Check(reopened.EbmlTimestampScale() == scale, "Matroska copy changed the Segment scale");
    Compare(ReadPacket(reopened).value(), sample);
  }

  auto audio = Fixture(true, false);
  audio.track.id = 1;
  auto sample = audio.packets.front();
  sample.track_id = audio.track.id;
  sample.pts = MediaTimestamp{0, 1};
  sample.dts.reset();
  sample.duration = MediaTimestamp{1024, 48000};
  const auto source = directory / "sample-clock.mka";
  auto writer = Take(MediaMuxer::Open(Output(source), ContainerFormat::Matroska, std::span(&audio.track, 1)));
  Check(!Take(writer.TryWrite(sample)), "Matroska rejected a single AAC packet");
  Take(writer.Finish());
  auto reader = Take(MediaDemuxer::Open(Take(Path(source).OpenRead())));
  Check(reader.EbmlTimestampScale() == std::chrono::milliseconds{1} && !reader.Tracks().front().timescale,
        "Matroska exposed a Segment tick as the AAC media clock");
  const auto packet = ReadPacket(reader).value();
  Compare(packet, sample);
  const auto target = directory / "sample-clock.m4a";
  const auto invalid = MediaMuxer::ValidateOutput(ContainerFormat::Mp4, reader.Tracks(),
                                                  {.ebml_timestamp_scale = reader.EbmlTimestampScale()});
  Check(!invalid.Succeeded() && invalid.Error().code == ContainerErrorCode::Unsupported,
        "MP4 accepted an EBML Segment clock");
  const auto zero_tick = MediaMuxer::ValidateOutput(ContainerFormat::Matroska, reader.Tracks(),
                                                    {.ebml_timestamp_scale = std::chrono::nanoseconds{0}});
  Check(!zero_tick.Succeeded() && zero_tick.Error().code == ContainerErrorCode::InvalidArgument,
        "Matroska accepted a zero Segment tick");
  auto m4a = Take(MediaMuxer::Open(Output(target), ContainerFormat::Mp4, reader.Tracks()));
  Check(!Take(m4a.TryWrite(packet)), "M4A could not copy AAC on its sample clock");
  Take(m4a.Finish());
  auto copied = Take(MediaDemuxer::Open(Take(Path(target).OpenRandomAccess())));
  Check(!copied.EbmlTimestampScale() && copied.Tracks().front().timescale == 48000,
        "M4A did not select the AAC sample clock");
  sample.dts = sample.pts;
  Compare(ReadPacket(copied).value(), sample);
}

void MatroskaSubtitle(const fs::path& path) {
  using namespace media::detail;
  using namespace media::detail::ebml;
  Bytes chapters;
  Master(chapters, 0x45b9, [](Bytes& edition) {
    Master(edition, 0xb6, [](Bytes& chapter) {
      PutUInt(chapter, 0x73c4, 27);
      PutUInt(chapter, 0x91, 0);
    });
  });
  Bytes additions;
  Master(additions, 0xa6, [](Bytes& more) { PutText(more, 0xa5, "cue identifier"); });
  const MediaTrack subtitle{.id = 1, .kind = TrackKind::Subtitle,
      .descriptions = {{.framing = PacketFraming::ContainerSample}},
      .matroska = MediaTrack::MatroskaAttributes{.uid = 394, .subtitle_codec = "S_TEXT/WEBVTT"}};
  const ContainerPacket cue{.track_id = 1, .pts = MediaTimestamp{2, 10}, .duration = MediaTimestamp{4, 10},
      .matroska = ContainerPacket::MatroskaAttributes{.invisible = true, .block_additions = BytesRef(std::move(additions))}};
  const auto file = Path(path);
  auto writer = Take(MediaMuxer::Open(Take(file.OpenWrite()), ContainerFormat::Matroska, std::span(&subtitle, 1),
                                      {.matroska_metadata = MatroskaMetadata{.chapters = BytesRef(std::move(chapters))}}));
  Check(!Take(writer.TryWrite(cue)), "Matroska did not accept the empty subtitle cue");
  Take(writer.Finish());
  const auto bytes = Take(file.ReadBytes());
  ByteView body(bytes);
  Check(ReadField(body).id == Header && ReadVint(body, true).value == Segment && ReadVint(body).unknown,
        "Matroska metadata fixture has an invalid Segment");
  const auto segment = body;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> positions;
  bool chapters_before_media = false;
  while (!body.empty()) {
    const auto offset = segment.size() - body.size();
    const auto id = ReadField(body).id;
    positions.emplace_back(id, offset);
    if (id == Cluster) break;
    chapters_before_media |= id == Chapters;
  }
  Check(chapters_before_media, "Matroska output put Chapters after the first Cluster");
  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto copy = ReadPacket(reader).value();
  Check(copy.pts == cue.pts && copy.duration == cue.duration && copy.data.AsBytes().empty() && copy.matroska &&
        copy.matroska->invisible && std::ranges::equal(copy.matroska->block_additions.AsBytes(), cue.matroska->block_additions.AsBytes()),
        "Matroska changed an invisible cue or its BlockAdditions");

  Bytes tags;
  Master(tags, 0x7373, [](Bytes& tag) {
    Master(tag, 0x63c0, [](Bytes& targets) { PutUInt(targets, 0x63c5, 394); });
    Master(tag, 0x67c8, [](Bytes& entry) {
      PutText(entry, 0x45a3, "TITLE");
      PutText(entry, 0x4487, "Caption track");
    });
  });
  const auto check_metadata = [&](const File& input) {
    auto source = Take(MediaDemuxer::Open(Take(input.OpenRandomAccess())));
    const auto metadata = Take(source.ReadMatroskaMetadata());
    Check(!metadata.chapters.AsBytes().empty() && metadata.tags.size() == 1 &&
          std::ranges::equal(metadata.tags.front().AsBytes(), tags), "Matroska lost metadata before or after the first Cluster");
    Check(ReadPacket(source).value().pts == cue.pts, "Matroska metadata discovery moved the packet cursor");
  };
  auto unindexed = bytes;
  PutElement(unindexed, Tags, tags);
  const auto tail_file = Path(path.parent_path() / "subtitle-tail-tags.mkv");
  Check(tail_file.WriteBytes(unindexed), "Could not write the Matroska metadata scan fixture");
  check_metadata(tail_file);

  Bytes padding;
  // A metadata scan would exhaust its element budget before reaching the indexed Tags.
  for (std::size_t i = 0; i < 65536; ++i) PutElement(padding, Void, {});
  positions.emplace_back(Tags, segment.size() + padding.size());
  const auto seek_head = [&](std::uint64_t base) {
    Bytes head;
    Master(head, SeekHead, [&](Bytes& entries) {
      for (const auto& [id, offset] : positions) {
        Master(entries, 0x4dbb, [&](Bytes& entry) {
          PutUInt(entry, 0x53ab, id);
          Bytes position;
          Put(position, base + offset);
          PutElement(entry, 0x53ac, position);
        });
      }
    });
    return head;
  };
  Bytes indexed(bytes.begin(), bytes.begin() + (bytes.size() - segment.size()));
  Append(indexed, seek_head(seek_head(0).size()));
  Append(indexed, segment);
  Append(indexed, padding);
  PutElement(indexed, Tags, tags);
  const auto indexed_file = Path(path.parent_path() / "subtitle-indexed-tags.mkv");
  Check(indexed_file.WriteBytes(indexed), "Could not write the Matroska metadata index fixture");
  check_metadata(indexed_file);
}

File MatroskaWithoutCues(const File& source, const fs::path& destination) {
  using namespace huxerui::media::detail;
  using namespace ebml;
  const auto bytes = Take(source.ReadBytes());
  ByteView data(bytes);
  const auto header = ReadField(data);
  Check(header.id == Header, "The no-Cues fixture has no EBML header");
  Bytes output;
  Master(output, Header, [&](Bytes& fields) {
    auto entries = header.data;
    while (!entries.empty()) {
      const auto entry = ReadField(entries);
      if (entry.id == 0x4282) PutText(fields, entry.id, "matroska");
      else PutElement(fields, entry.id, entry.data);
    }
  });
  Append(output, data);
  const auto file = Path(destination);
  Check(file.WriteBytes(output), "Could not write the Matroska no-Cues fixture");
  return file;
}

void ReorderedMatroskaAnchors(const fs::path& path) {
  using namespace huxerui::media::detail;
  using namespace ebml;
  Bytes bytes;
  Master(bytes, Header, [](Bytes& header) { PutText(header, 0x4282, "matroska"); });
  PutId(bytes, Segment);
  Put<std::uint8_t>(bytes, 0xff);
  Master(bytes, Info, [](Bytes& info) { PutUInt(info, 0x2ad7b1, 250000); });
  Master(bytes, Tracks, [](Bytes& entries) {
    Master(entries, 0xae, [](Bytes& track) {
      PutUInt(track, 0xd7, 1);
      PutUInt(track, 0x83, 1);
      PutText(track, 0x86, "V_VP9");
      Master(track, 0xe0, [](Bytes& video) {
        PutUInt(video, 0xb0, 64);
        PutUInt(video, 0xba, 48);
      });
    });
  });
  for (const auto ticks : {3000, 1000, 2000}) {
    Master(bytes, Cluster, [&](Bytes& cluster) {
      PutUInt(cluster, Timestamp, ticks);
      const Bytes sync{std::byte{0x81}, {}, {}, std::byte{0x80}, std::byte{0x82}};
      PutElement(cluster, SimpleBlock, sync);
    });
  }
  const auto file = Path(path);
  Check(file.WriteBytes(bytes), "Could not write reordered Matroska anchors");
  auto reader = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto forward = Take(reader.FindSeekPoint(1, {600, 1000}, SeekDirection::AtOrAfter));
  Check(forward && forward->presentation_time == MediaTimestamp{3, 4}, "Forward seek missed the reordered sync Block");
  const auto before = Take(reader.Seek(1, {600, 1000}));
  Check(before && before->presentation_time == MediaTimestamp{1, 2} && ReadPacket(reader)->pts == before->decode_start_pts,
        "Reverse seek missed the nearest reordered sync Block");
}

void WebmCuePreroll(const fs::path& path, bool late_audio) {
  using namespace media::detail;
  using namespace media::detail::ebml;
  const auto source = Path(fs::path(MEDIA_FIXTURES) / "container" / "preview-vp9-opus-no-cues.webm");
  auto reader = Take(MediaDemuxer::Open(Take(source.OpenRead())));
  const auto opus = reader.Tracks()[1].descriptions.front().initialization_data;
  const auto audio = *ReadPacket(reader), video = *ReadPacket(reader);
  Check(audio.track_id == 2 && video.track_id == 1, "Missing WebM test packets");
  auto block = [](Bytes& cluster, const ContainerPacket& packet, std::int16_t relative) {
    Bytes body;
    PutVint(body, packet.track_id);
    Put(body, relative);
    Put<std::uint8_t>(body, 0x80);
    Append(body, packet.data.AsBytes());
    PutElement(cluster, SimpleBlock, body);
  };
  Bytes segment;
  Master(segment, Info, [](Bytes&) {});
  Master(segment, Tracks, [&](Bytes& entries) {
    Master(entries, 0xae, [](Bytes& track) {
      PutUInt(track, 0xd7, 1);
      PutUInt(track, 0x83, 1);
      PutText(track, 0x86, "V_VP9");
      Master(track, 0xe0, [](Bytes& video) {
        PutUInt(video, 0xb0, 320);
        PutUInt(video, 0xba, 240);
      });
    });
    Master(entries, 0xae, [&](Bytes& track) {
      PutUInt(track, 0xd7, 2);
      PutUInt(track, 0x83, 2);
      PutText(track, 0x86, "A_OPUS");
      PutElement(track, 0x63a2, opus);
      PutUInt(track, 0x56aa, 6500000);
      PutUInt(track, 0x56bb, OpusSeekPreroll);
      Master(track, 0xe1, [](Bytes& audio) {
        PutFloat(audio, 0xb5, 48000);
        PutUInt(audio, 0x9f, 1);
      });
    });
  });
  const auto long_cluster = [](Bytes& cluster) {
    // A prefix scan would hit the Cluster element budget before reaching the indexed media.
    for (int i = 0; i < 65536; ++i) PutElement(cluster, Void, {});
  };
  Master(segment, Cluster, [&](Bytes& cluster) {
    PutUInt(cluster, Timestamp, 0);
    if (!late_audio) block(cluster, audio, 0);
    block(cluster, video, 0);
    if (late_audio) long_cluster(cluster);
  });
  if (!late_audio) Master(segment, Cluster, [&](Bytes& cluster) {
    PutUInt(cluster, Timestamp, 100);
    long_cluster(cluster);
  });
  const auto previous = segment.size();
  Master(segment, Cluster, [&](Bytes& cluster) {
    PutUInt(cluster, Timestamp, 800);
    block(cluster, video, 0);
    for (std::int16_t offset = 20; offset < 200; offset += 20) block(cluster, audio, offset);
  });
  const auto target = segment.size();
  Master(segment, Cluster, [&](Bytes& cluster) {
    PutUInt(cluster, Timestamp, 1000);
    block(cluster, video, 0);
    block(cluster, audio, 20);
  });
  const auto seek_head = [](std::uint64_t offset) {
    Bytes head;
    Master(head, SeekHead, [&](Bytes& payload) {
      Master(payload, 0x4dbb, [&](Bytes& entry) {
        PutUInt(entry, 0x53ab, Cues);
        Bytes position;
        Put(position, offset);
        PutElement(entry, 0x53ac, position);
      });
    });
    return head;
  };
  const auto head_size = seek_head(0).size();
  const auto head = seek_head(head_size + segment.size());
  Master(segment, Cues, [&](Bytes& entries) {
    for (const auto [time, offset] : {std::pair{800, previous}, {1000, target}}) {
      Master(entries, 0xbb, [&](Bytes& cue) {
        PutUInt(cue, 0xb3, time);
        Master(cue, 0xb7, [&](Bytes& position) {
          PutUInt(position, 0xf7, 1);
          PutUInt(position, 0xf1, head_size + offset);
        });
      });
    }
  });
  Bytes bytes;
  Master(bytes, Header, [](Bytes& header) { PutText(header, 0x4282, "webm"); });
  PutId(bytes, Segment);
  Put<std::uint8_t>(bytes, 0xff);
  Append(bytes, head);
  Append(bytes, segment);
  const auto file = Path(path);
  Check(file.WriteBytes(bytes), "Could not write the WebM Cue fixture");
  auto indexed = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  if (!late_audio) Check(ReadPacket(indexed)->track_id == 2, "The initial Opus packet was not read");
  const auto point = Take(indexed.Seek(1, {1, 1}));
  Check(point && point->presentation_time == MediaTimestamp{1, 1}, "WebM seek missed the video Cue");
  const auto audio_start = std::get<TrackDecodeStart>(*Take(indexed.Read()));
  Check(audio_start.track_id == 2 && audio_start.first_audible_pts ==
        (late_audio ? std::nullopt : std::optional{MediaTimestamp{0, 1}}) &&
        ReadPacket(indexed)->pts == MediaTimestamp{913500000, Nanoseconds}, "WebM seek missed Opus preroll near the Cue");
  if (late_audio) {
    const auto first = Take(indexed.Seek(1, {800, 1000}));
    Check(first && first->presentation_time == MediaTimestamp{800, 1000} &&
          ReadPacket(indexed)->track_id == 1 && ReadPacket(indexed)->pts == MediaTimestamp{813500000, Nanoseconds},
          "Late Opus prevented seeking to the first video Cue");
  }
  const auto picture = Take(indexed.FindSeekPoint(2, {970, 1000}));
  Check(picture && picture->presentation_time == MediaTimestamp{953500000, Nanoseconds} &&
        picture->decode_start_pts == MediaTimestamp{873500000, Nanoseconds}, "WebM audio reference seek missed the nearby Cue");
}

void MatroskaLacing(const fs::path& path, bool corrupt) {
  using namespace huxerui::media::detail;
  using namespace huxerui::media::detail::ebml;
  const auto audio = Fixture(true, false);
  Bytes bytes;
  Master(bytes, Header, [](Bytes& header) { PutText(header, 0x4282, "matroska"); });
  PutId(bytes, Segment);
  Put<std::uint8_t>(bytes, 0xff);
  Master(bytes, Info, [](Bytes&) {});
  Master(bytes, Tracks, [&](Bytes& tracks) {
    Master(tracks, 0xae, [&](Bytes& track) {
      PutUInt(track, 0xd7, 1);
      PutUInt(track, 0x83, 2);
      PutText(track, 0x86, "A_AAC");
      PutElement(track, 0x63a2, audio.track.descriptions.front().initialization_data);
      Master(track, 0xe1, [](Bytes& parameters) {
        PutFloat(parameters, 0xb5, 48000);
        PutUInt(parameters, 0x9f, 2);
      });
    });
  });
  // Unknown-sized sibling Clusters exercise both boundary detection and all three lace encodings.
  const std::array<std::vector<std::size_t>, 3> sizes{{{3, 4}, {3, 3}, {3, 2, 4}}};
  for (unsigned i = 0; i < sizes.size(); ++i) {
    PutId(bytes, Cluster);
    Put<std::uint8_t>(bytes, 0xff);
    PutUInt(bytes, Timestamp, i * 100);
    Bytes block;
    PutVint(block, 1);
    Put<std::int16_t>(block, 0);
    Put<std::uint8_t>(block, static_cast<std::uint8_t>(128 | ((i + 1) << 1)));
    Put<std::uint8_t>(block, static_cast<std::uint8_t>(sizes[i].size() - 1));
    if (i == 0) Put<std::uint8_t>(block, 3);
    if (i == 2) {
      PutVint(block, corrupt ? 100 : 3);
      PutVint(block, 62);
    }
    for (std::size_t j = 0; j < sizes[i].size(); ++j)
      block.insert(block.end(), sizes[i][j], static_cast<std::byte>(j + 1));
    PutElement(bytes, SimpleBlock, block);
  }
  Master(bytes, BlockGroup, [](Bytes& group) {
    Bytes block;
    PutVint(block, 1);
    Put<std::int16_t>(block, 80);
    Put<std::uint8_t>(block, 0);
    Put<std::uint8_t>(block, 1);
    PutElement(group, Block, block);
    PutInt(group, DiscardPadding, -1000000);
  });
  if (corrupt) {
    Master(bytes, Cues, [](Bytes& entries) {
      Master(entries, 0xbb, [](Bytes& point) {
        PutUInt(point, 0xb3, 0);
        Master(point, 0xb7, [](Bytes& position) {
          PutUInt(position, 0xf7, 1);
          PutUInt(position, 0xf1, 1u << 30);
        });
      });
    });
  }
  Check(Path(path).WriteBytes(bytes), "Could not write synthetic Matroska lace");
  auto input = Take(MediaDemuxer::Open(Take(Path(path).OpenRead())));
  Check(std::get<TrackDecodeStart>(*Take(input.Read())).track_id == 1, "Matroska lost its first decode start");
  for (unsigned i = 0; i < sizes.size(); ++i) {
    for (std::size_t j = 0; j < sizes[i].size(); ++j) {
      auto item = input.Read();
      if (corrupt && i == 2) {
        Check(!item.Succeeded() && item.Error().code == ContainerErrorCode::InvalidData,
              "Matroska demux accepted a corrupt lace length");
        auto random = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
        const auto point = random.FindSeekPoint(1, {0, 1});
        Check(!point.Succeeded() && point.Error().code == ContainerErrorCode::InvalidData,
              "Matroska demux accepted an out-of-range Cue");
        return;
      }
      const auto packet = std::get<ContainerPacket>(*Take(std::move(item)));
      Check(packet.data.AsBytes().size() == sizes[i][j] &&
            packet.data.AsBytes().front() == static_cast<std::byte>(j + 1) &&
            packet.pts == MediaTimestamp{static_cast<std::int64_t>(i * 100000000) +
                         ToNs({static_cast<std::int64_t>(j * 1024), 48000}), Nanoseconds},
            "Matroska lace lost a packet boundary or timestamp");
    }
  }
  const auto trimmed = *ReadPacket(input);
  Check(trimmed.pts == MediaTimestamp{280, 1000} && trimmed.discard_padding == MediaTimestamp{-1, 1000},
        "Matroska did not preserve leading packet trim");
  Check(!Take(input.Read()), "Matroska did not end after its last unknown-sized Cluster");
  auto random = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
  const auto point = random.FindSeekPoint(1, {0, 1});
  Check(point.Succeeded() && point.Value() && point.Value()->presentation_time == MediaTimestamp{0, 1},
        "Matroska scan missed the laced track's first Block");
}

void ImportExtensions(const fs::path& directory) {
  const auto fixtures = fs::path(MEDIA_FIXTURES) / "container";
  struct ImportCase { const char* input; ContainerFormat source, target; CodecId video; };
  const ImportCase cases[]{
      {"import-avc-aac.ts", ContainerFormat::MpegTs, ContainerFormat::Mp4, CodecId::H264},
      {"import-hevc-aac.ts", ContainerFormat::MpegTs, ContainerFormat::Mp4, CodecId::Hevc},
      {"import-avc-pcm.avi", ContainerFormat::Avi, ContainerFormat::Mov, CodecId::H264},
      {"inband-avc3.mp4", ContainerFormat::Mp4, ContainerFormat::Mp4, CodecId::H264},
      {"inband-hev1.mp4", ContainerFormat::Mp4, ContainerFormat::Mp4, CodecId::Hevc},
      {"import-avc.h264", ContainerFormat::AnnexB, ContainerFormat::Mp4, CodecId::H264},
      {"import-hevc.h265", ContainerFormat::AnnexB, ContainerFormat::Mp4, CodecId::Hevc},
      {"preview-av1.mp4", ContainerFormat::Mp4, ContainerFormat::Mp4, CodecId::Av1},
  };
  for (std::size_t test = 0; test < std::size(cases); ++test) {
    const auto& entry = cases[test];
    std::cout << "Checking " << entry.input << std::endl;
    auto source = Take(MediaDemuxer::Open(Take(Path(fixtures / entry.input).OpenRandomAccess())));
    Check(source.Format() == entry.source, "Import format was not detected");
    std::vector<MediaTrack> tracks(source.Tracks().begin(), source.Tracks().end());
    const auto video = std::ranges::find(tracks, TrackKind::Video, &MediaTrack::kind);
    Check(video != tracks.end() && video->descriptions.front().codec == entry.video &&
          !video->descriptions.front().initialization_data.empty(), "Import lost its video configuration");
    const auto video_index = std::size_t(video - tracks.begin());
    std::vector<std::vector<ContainerPacket>> packets(tracks.size());
    while (auto packet = ReadPacket(source)) {
      const auto track = std::ranges::find(tracks, packet->track_id, &MediaTrack::id);
      auto& output = packets[track - tracks.begin()];
      if (entry.source == ContainerFormat::AnnexB) {
        Check(!packet->pts && !packet->dts && !packet->duration, "Raw Annex B invented a timeline");
        packet->pts = packet->dts = MediaTimestamp{static_cast<std::int64_t>(output.size()), 12};
        packet->duration = MediaTimestamp{1, 12};
        track->timescale = 12;
      }
      output.push_back(std::move(*packet));
    }
    const auto& images = packets[video_index];
    Check(images.size() >= 4 && images.front().sync_sample == true, "Import did not preserve random access");
    if (entry.source == ContainerFormat::MpegTs)
      Check(source.StartTime() == MediaTimestamp{0, 1} && images.front().dts->ticks < 0,
            "MPEG-TS import did not preserve reordered decoding while shifting the presentation origin");
    if (entry.source != ContainerFormat::AnnexB) {
      const auto target = *images[images.size() - 1].pts;
      const auto point = Take(source.Seek(video->id, target, SeekDirection::AtOrBefore));
      Check(point && point->presentation_time.Compare(target) <= 0, "Import could not seek to a key picture");
    }
    const bool in_band = entry.source == ContainerFormat::Mp4 && entry.video != CodecId::Av1;
    if (entry.source == ContainerFormat::AnnexB || in_band) {
      auto raw = *video;
      raw.edits.clear();
      raw.descriptions.front().pixel_aspect_ratio.reset();
      raw.descriptions.front().video_extensions.clear();
      const auto elementary = directory / ("elementary-" + std::to_string(test));
      auto writer = Take(MediaMuxer::Open(Output(elementary), ContainerFormat::AnnexB, std::span(&raw, 1)));
      for (const auto& picture : images) Check(!Take(writer.TryWrite(picture)), "Annex B requested another track");
      Take(writer.Finish());
      auto stream = Take(MediaDemuxer::Open(Take(Path(elementary).OpenRandomAccess())));
      const auto raw_tracks = stream.Tracks();
      const auto& descriptions = raw_tracks.front().descriptions;
      const bool change = in_band && entry.video == CodecId::H264;
      Check(stream.Format() == ContainerFormat::AnnexB && descriptions.size() == (change ? 2 : 1) &&
            descriptions.front().codec == entry.video, "Annex B did not preserve configuration boundaries");
      std::size_t index = 0;
      while (auto sample = ReadPacket(stream)) {
        Check(index < images.size() && !sample->pts && !sample->dts && sample->sync_sample == images[index].sync_sample &&
              sample->sample_description_index == (change && index >= 12 ? 2 : 1), "Annex B changed an access unit");
        if (!in_band)
          Check(std::ranges::equal(sample->data.AsBytes(), images[index].data.AsBytes()), "Annex B changed a picture");
        ++index;
      }
      Check(index == images.size(), "Annex B lost a picture");
    }
    const auto path = directory / ("import-copy-" + std::to_string(test));
    const auto layout = entry.video == CodecId::Av1 ? ContainerLayout::Fragmented : ContainerLayout::Default;
    auto mux = Take(MediaMuxer::Open(Output(path), entry.target, tracks, {.layout = layout}));
    std::vector<std::size_t> positions(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i)
      if (packets[i].empty()) Take(mux.EndTrack(tracks[i].id));
    std::size_t attempts = 0;
    for (std::size_t i = 0; i < tracks.size();) {
      if (positions[i] == packets[i].size()) { ++i; continue; }
      Check(++attempts < 100000, "Import copy made no progress");
      if (const auto request = Take(mux.TryWrite(packets[i][positions[i]]))) {
        i = std::ranges::find(tracks, *request, &MediaTrack::id) - tracks.begin();
        Check(i < tracks.size(), "Import copy requested an absent track");
      } else if (++positions[i] == packets[i].size()) {
        Take(mux.EndTrack(tracks[i].id));
        i = 0;
      }
    }
    Take(mux.Finish());
    auto copied = Take(MediaDemuxer::Open(Take(Path(path).OpenRandomAccess())));
    Check(copied.Format() == entry.target && copied.Layout() == layout, "Import remux wrote the wrong format");
    if (in_band) {
      const auto copied_tracks = copied.Tracks();
      const auto& description = copied_tracks.front().descriptions.front();
      Check(description.sample_entry == video->descriptions.front().sample_entry &&
            description.initialization_data == video->descriptions.front().initialization_data,
            "MP4 copy changed an in-band sample entry or its configuration");
    }
    std::ranges::fill(positions, 0);
    Bytes pcm;
    while (const auto packet = ReadPacket(copied)) {
      const auto track = std::ranges::find(tracks, packet->track_id, &MediaTrack::id);
      Check(track != tracks.end(), "Import remux changed a track ID");
      const auto index = static_cast<std::size_t>(track - tracks.begin());
      if (entry.source == ContainerFormat::Avi && track->kind == TrackKind::Audio) {
        const auto bytes = packet->data.AsBytes();
        pcm.insert(pcm.end(), bytes.begin(), bytes.end());
        continue;
      }
      Check(positions[index] < packets[index].size(), "Import remux added a packet");
      const auto& original = packets[index][positions[index]++];
      Check(std::ranges::equal(packet->data.AsBytes(), original.data.AsBytes()) &&
            packet->duration == original.duration, "Import remux changed a packet or its duration");
      if (in_band) Check(packet->pts == original.pts && packet->dts == original.dts, "MP4 copy changed video timing");
    }
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      if (entry.source == ContainerFormat::Avi && tracks[i].kind == TrackKind::Audio) {
        std::size_t offset = 0;
        for (const auto& packet : packets[i]) {
          const auto bytes = packet.data.AsBytes();
          Check(bytes.size() <= pcm.size() - offset &&
                std::ranges::equal(bytes, std::span(pcm).subspan(offset, bytes.size())), "AVI remux changed PCM samples");
          offset += bytes.size();
        }
        Check(offset == pcm.size(), "AVI remux changed the PCM sample count");
      } else Check(positions[i] == packets[i].size(), "Import remux lost a packet");
      if (entry.source == ContainerFormat::MpegTs || entry.source == ContainerFormat::Avi)
        Check(copied.PresentationRange(tracks[i].id) == source.PresentationRange(tracks[i].id),
              "Import remux changed a track presentation interval");
    }
    if (layout == ContainerLayout::Fragmented) {
      const auto point = Take(copied.Seek(video->id, {0, 1}, SeekDirection::AtOrAfter));
      Check(point && ReadPacket(copied)->sync_sample == true, "AV1 fMP4 could not seek to its key picture");
    }
  }
}

void StandaloneSubtitles(const fs::path& directory) {
  const std::string_view srt = "1\n00:00:00,200 --> 00:00:01,100\nfirst cue\nsecond line\n\n"
      "2\n00:00:00,800 --> 00:00:01,550\nsecond cue\n\n";
  const std::string_view web = "WEBVTT example\n\nSTYLE\n::cue { color: white }\n\n"
      "cue-one\n00:00:00.200 --> 00:00:01.100 align:start\nfirst <00:00:00.450>cue\n\n"
      "NOTE retained comment\n\n00:00:00.800 --> 00:00:01.550\nsecond cue\n\n";
  for (const auto [format, text, suffix] : {std::tuple{ContainerFormat::Srt, srt, ".srt"},
                                          std::tuple{ContainerFormat::WebVtt, web, ".vtt"}}) {
    const auto input = directory / (std::string("subtitle-input") + suffix);
    std::ofstream(input, std::ios::binary) << text;
    auto reader = Take(MediaDemuxer::Open(Take(Path(input).OpenRandomAccess())));
    Check(reader.Format() == format && reader.Tracks().front().kind == TrackKind::Subtitle, "Subtitle format was not detected");
    const auto mkv = directory / (std::string("subtitle-track") + suffix + ".mkv");
    auto mux = Take(MediaMuxer::Open(Output(mkv), ContainerFormat::Matroska, reader.Tracks()));
    while (const auto packet = ReadPacket(reader)) Check(!Take(mux.TryWrite(*packet)), "Subtitle track could not be written");
    Take(mux.Finish());

    auto track = Take(MediaDemuxer::Open(Take(Path(mkv).OpenRandomAccess())));
    const auto anchor = Take(track.Seek(1, {750, 1000}, SeekDirection::AtOrAfter));
    Check(anchor && ReadPacket(track)->pts == MediaTimestamp{800, 1000}, "Matroska subtitle seek selected the wrong cue");
    Check(Take(track.Seek(1, {200, 1000})).has_value(), "Matroska subtitle seek could not rewind");
    const auto output = directory / (std::string("subtitle-output") + suffix);
    auto text_mux = Take(MediaMuxer::Open(Output(output), format, track.Tracks()));
    bool first = true;
    while (const auto packet = ReadPacket(track)) {
      if (first && format == ContainerFormat::WebVtt) {
        const auto data = packet->data.AsBytes();
        Check(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()) == "first <00:00:00.250>cue",
              "Matroska changed the relative cue timestamp");
      }
      first = false;
      Check(!Take(text_mux.TryWrite(*packet)), "Subtitle track could not be extracted");
    }
    Take(text_mux.Finish());
    const auto bytes = Take(Path(output).ReadBytes());
    Check(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == text,
          "Subtitle round trip changed cue timing, text, or metadata");
    auto readback = Take(MediaDemuxer::Open(Take(Path(output).OpenRandomAccess())));
    const auto point = Take(readback.Seek(1, {750, 1000}, SeekDirection::AtOrAfter));
    Check(point && ReadPacket(readback)->pts == MediaTimestamp{800, 1000}, "Subtitle seek selected the wrong cue");
  }
}
} // namespace

int main(int argc, char** argv) {
  const auto path = argc == 2 ? fs::path(argv[1]) : fs::temp_directory_path() /
      ("huxerui-container-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const std::array names{"regular.mp4", "fragmented.mp4", "audio.wav", "audio.rf64.wav", "audio.aac",
                         "hevc.mov", "hevc.mp4", "hev1.mp4", "prores-pcm.mov", "hevc-fragmented.mp4",
                         "hevc-aac.mkv", "vp9-opus.webm", "opus.webm", "lace.mka", "lace-invalid.mka",
                         "avc-aac.mkv", "vp8-opus.webm", "fast-start.mp4"};
  try {
    Check(fs::create_directory(path), "Could not create a fresh container test directory");
    Mp4(path / names[0], ContainerLayout::Default);
    Mp4(path / names[1], ContainerLayout::Fragmented);
    Wave(path / names[2], ContainerFormat::Wave);
    Wave(path / names[3], ContainerFormat::Rf64);
    Wave(path / "wave64.w64", ContainerFormat::Wave64);
#if !defined(_WIN32)
    SparseWave64(path);
#endif
    PcmContainers(path);
    CafPacketDurations(path);
    Adts(path / names[4]);
    ImportedAdts(path);
    AdtsAcrossPes(path);
    ImportedCompressedAudio(path);
    Mov(path / names[5], true, ContainerFormat::Mov);
    Mov(path / names[6], true, ContainerFormat::Mp4);
    Mov(path / names[7], true, ContainerFormat::Mp4, true);
    Mov(path / names[8], false, ContainerFormat::Mov);
    Mov(path / names[9], true, ContainerFormat::Mp4, false, ContainerLayout::Fragmented);
    EbmlRoundTrip(path / names[10], "mkv-hevc-aac.mkv", ContainerFormat::Matroska, CodecId::Hevc);
    EbmlRoundTrip(path / names[11], "webm-vp9-opus.webm", ContainerFormat::WebM, CodecId::Vp9);
    EbmlRoundTrip(path / names[12], "webm-opus.webm", ContainerFormat::WebM);
    MatroskaLacing(path / names[13], false);
    MatroskaLacing(path / names[14], true);
    EbmlRoundTrip(path / names[15], "mkv-avc-aac.mkv", ContainerFormat::Matroska, CodecId::H264);
    EbmlRoundTrip(path / names[16], "webm-vp8-opus.webm", ContainerFormat::WebM, CodecId::Vp8);
    Mp4(path / names[17], ContainerLayout::FastStart);
    const auto no_cues = Path(fs::path(MEDIA_FIXTURES) / "container" / "preview-vp9-opus-no-cues.webm");
    EbmlWithoutCues(no_cues);
    EbmlWithoutCues(MatroskaWithoutCues(no_cues, path / "vp9-opus-no-cues.mkv"));
    ReorderedMatroskaAnchors(path / "reordered-anchors.mkv");
    PreciseVpxCopy(path, "vp8");
    PreciseVpxCopy(path, "vp9");
    MatroskaClockSeparation(path);
    MatroskaSubtitle(path / "subtitle.mkv");
    ImportExtensions(path);
    StandaloneSubtitles(path);
    WebmCuePreroll(path / "webm-cue-preroll.webm", false);
    WebmCuePreroll(path / "webm-cue-late-opus.webm", true);
    AudioFormats(path);
    M4a(path);
    EmptyM4aMetadata(path);
    DescriptionsAndEdits(path / "descriptions.mp4", ContainerLayout::Default);
    DescriptionsAndEdits(path / "descriptions-fragmented.mp4", ContainerLayout::Fragmented);
    TimelineMapping();
    AacEditSeek(path / "aac-edit-seek.m4a", ContainerLayout::Default);
    AacEditSeek(path / "aac-edit-seek-fragmented.m4a", ContainerLayout::Fragmented);
    FragmentedAacTrim(path / "trim-fragmented.mp4");
    FragmentSeekAndSharedMedia(path);
    GrowingAndIndexedMp4(path);
    QuickTimeMetadata(path / "timed-metadata-copy.mov");
    if (argc != 2) fs::remove_all(path);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
