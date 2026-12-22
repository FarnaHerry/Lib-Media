#include <huxerui/file.h>
#include <huxerui/media_codec.h>
#include <huxerui/media_container.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

using namespace huxerui;
using namespace huxerui::media;
namespace fs = std::filesystem;

namespace {
void Check(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}

template<class T, class E> T Take(Result<T, E> result) {
  if (!result.Succeeded()) throw std::runtime_error(result.Error().message);
  return std::move(result).Value();
}

template<class F> void Wait(F ready) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (!ready()) {
    Check(std::chrono::steady_clock::now() < deadline, "Encoder stalled");
#ifdef __EMSCRIPTEN__
    emscripten_sleep(1);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
  }
}

auto WatchCleanup(auto& config) {
  auto status = std::make_shared<std::atomic<int>>(0);
  config.cleanup_completed = [status](CodecResult<void> result) { *status = result.Succeeded() ? 1 : -1; };
  return [status](auto& encoder) {
    encoder.Close();
    Wait([&] { return status->load() != 0; });
    Check(status->load() == 1, "Encoder cleanup failed");
  };
}

struct Stream {
  MediaTrack track;
  std::vector<ContainerPacket> packets;
};

Stream Opus(unsigned samples, AudioChannelLayout layout, std::int64_t start = 0) {
  AudioEncoderConfig config{.input = {48000, AudioSampleFormat::S16}, .bitrate = 96000, .codec = CodecId::Opus};
  config.input.channel_layout = layout;
  const auto close = WatchCleanup(config);
  auto encoder = Take(AudioEncoder::Create(config));
  const auto channels = config.input.ChannelCount();
  auto pcm = std::make_shared<std::vector<std::int16_t>>(samples * channels);
  for (unsigned i = 0; i < pcm->size(); ++i)
    (*pcm)[i] = std::int16_t(12000 * std::sin(0.06 * (i / channels)));
  const auto bytes = std::as_bytes(std::span(*pcm));
  for (unsigned offset = 0; offset < samples;) {
    const auto count = std::min(samples - offset, 577u);
    const auto data = bytes.subspan(offset * channels * 2, count * channels * 2);
    AudioFrame frame{config.input, {start + offset, 48000}, count, {BufferReference(data, pcm)}};
    Wait([&] { return Take(encoder.TrySubmit(frame)) == SubmitStatus::Accepted; });
    offset += count;
  }
  Take(encoder.Finish());
  Stream stream{{.id = 1, .kind = TrackKind::Audio, .timescale = 48000}};
  bool summarized = false;
  Wait([&] {
    auto value = Take(encoder.TryRead());
    if (!value) return false;
    if (auto* format = std::get_if<AudioEncodeFormat>(&*value)) {
      const auto& head = format->initialization_data;
      Check(format->codec == CodecId::Opus && format->channel_layout == layout && head.size() == 19 &&
          std::to_integer<unsigned>(head[9]) == channels && head[18] == std::byte{}, "Missing OpusHead");
      stream.track.priming_samples = std::to_integer<unsigned>(head[10]) | (std::to_integer<unsigned>(head[11]) << 8);
      stream.track.descriptions.push_back({.codec = CodecId::Opus, .initialization_data = head,
          .sample_rate = 48000, .channel_count = channels});
    } else if (auto* packet = std::get_if<EncodedPacket>(&*value)) {
      Check(!summarized && stream.track.priming_samples && packet->key_frame &&
          packet->duration == MediaTimestamp{960, 48000}, "Invalid Opus packet");
      const auto pts = start + std::int64_t(stream.packets.size()) * 960 - std::int64_t(*stream.track.priming_samples);
      Check(packet->pts == MediaTimestamp{pts, 48000} && packet->pts.timescale == 48000, "Opus PTS drift");
      stream.packets.push_back({1, packet->data, packet->pts, {}, packet->duration, true});
    } else if (auto* summary = std::get_if<AudioEncodeSummary>(&*value)) {
      Check(!summarized && summary->input_start == MediaTimestamp{start, 48000} && summary->input_samples == samples &&
          summary->priming_samples && summary->priming_samples == stream.track.priming_samples && summary->padding_samples &&
          *summary->padding_samples < 960 && summary->encoded_samples == stream.packets.size() * 960 &&
          summary->encoded_samples == samples + *summary->priming_samples + *summary->padding_samples, "Incorrect Opus trim");
      if (*summary->padding_samples)
        stream.packets.back().discard_padding = MediaTimestamp{std::int64_t(*summary->padding_samples), 48000};
      summarized = true;
    } else return true;
    return false;
  });
  Check(summarized, "Missing Opus sample accounting");
  close(encoder);
  return stream;
}

Stream Video(CodecId codec, VideoPixelFormat layout) {
  VideoEncoderConfig config{.input = {320, 240, {0, 0, 320, 240}}, .frame_rate_numerator = 30000,
      .frame_rate_denominator = 1001, .bitrate = 500000, .codec = codec};
  config.input.pixel_format = layout;
  const auto close = WatchCleanup(config);
  auto encoder = Take(VideoEncoder::Create(config));
  constexpr unsigned luma = 320 * 240;
  auto pixels = std::make_shared<Bytes>(luma * 3 / 2, std::byte{128});
  BufferReference data(*pixels, pixels);
  VideoFrame frame{config.input, {}, MediaTimestamp{3003, 90000}, {{data.Slice(0, luma), 320, 1}}};
  if (layout == VideoPixelFormat::I420) {
    frame.planes.push_back({data.Slice(luma, luma / 4), 160, 1});
    frame.planes.push_back({data.Slice(luma + luma / 4, luma / 4), 160, 1});
  } else frame.planes.push_back({data.Slice(luma, luma / 2), 320, 2});
  Stream stream{{.id = 2, .kind = TrackKind::Video, .timescale = 90000}};
  auto read = [&] {
    auto value = Take(encoder.TryRead());
    if (!value) return false;
    if (auto* format = std::get_if<VideoEncodeFormat>(&*value)) {
      Check(format->codec == codec && format->initialization_data.empty(), "Unexpected VP8/VP9 configuration");
      stream.track.descriptions.push_back({.codec = codec, .coded_width = format->width, .coded_height = format->height});
    } else if (auto* packet = std::get_if<EncodedPacket>(&*value)) {
      const auto index = std::int64_t(stream.packets.size());
      Check(packet->pts == MediaTimestamp{index * 3003, 90000} && packet->pts.timescale == 90000 &&
          packet->dts == packet->pts && packet->duration == frame.duration, "VP8/VP9 lost input timing");
      stream.packets.push_back({2, packet->data, packet->pts, packet->dts, packet->duration, packet->key_frame});
    } else return true;
    return false;
  };
  for (unsigned i = 0; i < 6; ++i) {
    if (i == 3) {
      Wait([&] {
        Check(!read(), "VP8/VP9 ended before the key frame request");
        return !stream.packets.empty();
      });
      Take(encoder.RequestKeyFrame());
    }
    frame.pts = {3003 * i, 90000};
    std::fill_n(pixels->begin(), luma, std::byte(32 + i * 24));
    Wait([&] { return Take(encoder.TrySubmit(frame)) == SubmitStatus::Accepted; });
  }
  Take(encoder.Finish());
  Wait(read);
  Check(stream.packets.size() == 6 && stream.packets.front().sync_sample == true &&
      std::ranges::count(stream.packets, true, &ContainerPacket::sync_sample) >= 2, "VP8/VP9 lost a picture or key frame request");
  close(encoder);
  return stream;
}

#ifdef MEDIA_TEST_VPX
void CheckVideo(const Stream& stream, VideoPixelFormat layout) {
  VideoDecoderConfig config{.width = 320, .height = 240, .output = layout,
      .codec = stream.track.descriptions.front().codec, .acceleration = VideoAcceleration::PreferSoftware};
  const auto close = WatchCleanup(config);
  auto decoder = Take(VideoDecoder::Create(config));
  unsigned pictures = 0;
  auto read = [&] {
    auto value = Take(decoder.TryRead());
    if (!value) return false;
    if (const auto* frame = std::get_if<VideoFrame>(&*value)) {
      const auto& packet = stream.packets.at(pictures);
      Check(frame->Validate() && frame->format.pixel_format == layout && frame->pts == packet.pts &&
          frame->pts.timescale == 90000 && frame->duration == packet.duration, "VP8/VP9 decoded timing or geometry changed");
      const auto y = std::to_integer<int>(frame->planes.front().data.AsBytes().front());
      Check(std::abs(y - int(32 + pictures * 24)) <= 6, "VP8/VP9 decoded the wrong picture");
      ++pictures;
    }
    return std::holds_alternative<EndOfStream>(*value);
  };
  for (const auto& packet : stream.packets) {
    EncodedPacket input{packet.data, *packet.pts, packet.dts, packet.duration, packet.sync_sample.value_or(false)};
    Wait([&] {
      Check(!read(), "VP8/VP9 ended before drain");
      return Take(decoder.TrySubmit(input)) == SubmitStatus::Accepted;
    });
  }
  Take(decoder.Finish());
  Wait(read);
  Check(pictures == stream.packets.size(), "VP8/VP9 decoder lost visible frames");
  close(decoder);
}
#endif

void RoundTrip(const fs::path& path, ContainerFormat format, const Stream& audio, const Stream* video = nullptr,
               MediaMuxerOptions options = {}) {
  const File file(path.u8string());
  std::vector tracks{audio.track};
  if (video) tracks.push_back(video->track);
  const std::array streams{&audio, video};
  auto mux = Take(MediaMuxer::Open(Take(file.OpenRandomAccess(FileAccessMode::ReadWrite, FileOpenMode::CreateNew)),
      format, tracks, options));
  std::array<std::size_t, 2> pos{};
  std::size_t index = 0;
  while (pos[0] < audio.packets.size() || (video && pos[1] < video->packets.size())) {
    const auto& packets = streams[index]->packets;
    auto need = Take(mux.TryWrite(packets.at(pos[index])));
    if (need) {
      Check(video && *need == 2 - index, "Unexpected interleaver request");
      index = 1 - index;
    } else if (++pos[index] == packets.size()) {
      Take(mux.EndTrack(tracks[index].id));
      index = 1 - index;
    }
  }
  Take(mux.Finish());
  auto demux = Take(MediaDemuxer::Open(Take(file.OpenRandomAccess())));
  const auto actual = demux.Tracks();
  Check(actual.size() == tracks.size() && actual[0].priming_samples == audio.track.priming_samples &&
      actual[0].descriptions.front().initialization_data == audio.track.descriptions.front().initialization_data,
      "Container changed OpusHead or pre-skip");
  if (format != ContainerFormat::Ogg)
    Check(demux.EbmlTimestampScale() == options.ebml_timestamp_scale.value_or(std::chrono::microseconds(100)),
        "Wrong EBML clock");
  pos = {};
  while (auto item = Take(demux.Read())) {
    const auto* packet = std::get_if<ContainerPacket>(&*item);
    if (!packet) continue;
    const auto track = packet->track_id == actual.front().id ? 0u : 1u;
    Check(track < tracks.size() && packet->pts, "Unexpected output packet");
    const auto& expected = streams[track]->packets.at(pos[track]++);
    Check(std::ranges::equal(expected.data.AsBytes(), packet->data.AsBytes()), "Packet payload changed");
    if (track) {
      const auto delta = packet->pts->Rescale(1000000)->ticks - expected.pts->Rescale(1000000)->ticks;
      Check(std::abs(delta) <= (options.ebml_timestamp_scale ? 1 : 50) && packet->sync_sample == expected.sync_sample,
          "VP8/VP9 packet lost precision or random-access information");
    } else {
      const auto trim = packet->discard_padding ? packet->discard_padding->Rescale(48000)->ticks : 0;
      Check(packet->pts->Rescale(48000) == expected.pts && packet->duration && packet->duration->Rescale(48000) == expected.duration &&
          trim == (expected.discard_padding ? expected.discard_padding->ticks : 0), "Opus samples shifted after muxing");
    }
  }
  Check(pos[0] == audio.packets.size() && (!video || pos[1] == video->packets.size()), "Container lost packets");
  if (video) Check(Take(demux.Seek(actual[1].id, {190, 1000})).has_value(), "Missing VP8/VP9 seek anchor");
  Take(demux.Close());
}
}

int Run(int argc, char** argv) {
  try {
    const auto root = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() /
        ("lib-media-opus-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root);
    Opus(5760, AudioChannelLayout::Stereo, 48001);
    for (const auto count : {1u, 648u, 961u, 9503u}) {
      const auto audio = Opus(count, count < 1000 ? AudioChannelLayout::Mono : AudioChannelLayout::Stereo);
      RoundTrip(root / (std::to_string(count) + ".ogg"), ContainerFormat::Ogg, audio);
      if (count == 9503) {
        std::optional<Stream> video;
#if defined(MEDIA_TEST_VPX) || (!defined(__APPLE__) && !defined(_WIN32))
        video = Video(CodecId::Vp9, VideoPixelFormat::I420);
#endif
        RoundTrip(root / "export.webm", ContainerFormat::WebM, audio, video ? &*video : nullptr);
        if (video) video = Video(CodecId::Vp9, VideoPixelFormat::NV12);
        RoundTrip(root / "export.mkv", ContainerFormat::Matroska, audio, video ? &*video : nullptr,
            {.ebml_timestamp_scale = std::chrono::microseconds(1)});
        if (video) {
          const auto vp8 = Video(CodecId::Vp8, VideoPixelFormat::NV12);
          RoundTrip(root / "vp8.webm", ContainerFormat::WebM, audio, &vp8);
          RoundTrip(root / "vp8.mkv", ContainerFormat::Matroska, audio, &vp8);
#ifdef MEDIA_TEST_VPX
          CheckVideo(vp8, VideoPixelFormat::I420);
          CheckVideo(*video, VideoPixelFormat::NV12);
#endif
        }
      }
    }
    if (argc <= 1) fs::remove_all(root);
    std::cout << "Opus trim and container packet round trips passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

#ifdef __EMSCRIPTEN__
int main() { return Run(0, nullptr); }
#else
int main(int argc, char** argv) { return Run(argc, argv); }
#endif
