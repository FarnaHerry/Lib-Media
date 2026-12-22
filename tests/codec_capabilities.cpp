#include <huxerui/media_codec.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <mutex>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#include <thread>
#endif

using namespace huxerui::media;
namespace {
void Check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class T> struct Reply {
  std::mutex mutex;
  std::optional<CodecResult<T>> result;
  int calls = 0;
  void Receive(CodecResult<T> value) {
    std::lock_guard lock(mutex);
    ++calls;
    if (!result) result = std::move(value);
  }

  bool Ready() { std::lock_guard lock(mutex); return result.has_value(); }

  T Take() {
    std::lock_guard lock(mutex);
    Check(calls == 1, "A capability query did not complete exactly once");
    if (!result->Succeeded()) throw std::runtime_error(result->Error().message);
    return std::move(*result).Value();
  }
};
void Range(const std::optional<CodecUIntRange>& range) {
  if (range) Check(range->maximum >= range->minimum && range->step > 0, "Invalid capability range");
}

void Limits(const CodecAudioLimits& value) { Range(value.sample_rate); Range(value.channels); Range(value.bitrate); }

void Limits(const CodecVideoLimits& value) {
  Range(value.width); Range(value.height); Range(value.bitrate);
  if (value.width_alignment) Check(*value.width_alignment > 0, "Invalid width alignment");
  if (value.height_alignment) Check(*value.height_alignment > 0, "Invalid height alignment");
  if (value.maximum_frame_rate) Check(std::isfinite(*value.maximum_frame_rate) && *value.maximum_frame_rate > 0, "Invalid frame-rate bound");
}

template<class T> void Candidates(const std::vector<CodecCapability<T>>& values, CodecSupport availability) {
  Check(!values.empty(), "Capability candidates were omitted");
  if (availability == CodecSupport::Unsupported) for (const auto& value : values)
    Check(value.support == CodecSupport::Unsupported, "Unavailable component advertised usable candidates");
}

template<class T> void Audio(const T& value) {
  Limits(value.library_limits); Limits(value.platform_limits);
  Candidates(value.sample_formats, value.availability); Candidates(value.packings, value.availability);
  Candidates(value.sample_rates, value.availability); Candidates(value.channel_layouts, value.availability);
}

const char* Support(CodecSupport value) {
  return value == CodecSupport::Supported ? "supported" : value == CodecSupport::Unsupported ? "unsupported" : "unknown";
}
}

int main() {
  try {
    Reply<AudioDecoderCapabilities> audio_decoder;
    Reply<VideoDecoderCapabilities> video_decoder;
    Reply<AudioEncoderCapabilities> audio_encoder;
    Reply<VideoEncoderCapabilities> video_encoder;
    constexpr std::array audio_codecs{CodecId::Opus, CodecId::Flac, CodecId::Mp3, CodecId::Vorbis, CodecId::Alac};
    constexpr std::array pictures{CodecId::Hevc, CodecId::Vp8, CodecId::Vp9, CodecId::Av1, CodecId::ProRes};
    std::array<Reply<VideoDecoderCapabilities>, pictures.size()> decoders;
    std::array<Reply<VideoEncoderCapabilities>, pictures.size()> encoders;
    Reply<AudioEncoderCapabilities> flac, mp3, opus, vorbis, alac;
    Reply<AudioDecoderCapabilities> imported;
    AudioDecoder::QueryCapabilities(CodecId::Ac3, [&](auto result) { imported.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities(CodecId::Vorbis, [&](auto result) { vorbis.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities(CodecId::Alac, [&](auto result) { alac.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities(CodecId::Opus, [&](auto result) { opus.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities(CodecId::Flac, [&](auto result) { flac.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities(CodecId::Mp3, [&](auto result) { mp3.Receive(std::move(result)); });
    for (std::size_t i = 0; i < pictures.size(); ++i) {
      VideoDecoder::QueryCapabilities(pictures[i], [&, i](auto result) { decoders[i].Receive(std::move(result)); });
      VideoEncoder::QueryCapabilities(pictures[i], [&, i](auto result) { encoders[i].Receive(std::move(result)); });
    }
    std::array<Reply<AudioDecoderCapabilities>, audio_codecs.size()> audio_queries;
    AudioDecoder::QueryCapabilities([&](auto result) { audio_decoder.Receive(std::move(result)); });
    VideoDecoder::QueryCapabilities([&](auto result) { video_decoder.Receive(std::move(result)); });
    AudioEncoder::QueryCapabilities([&](auto result) { audio_encoder.Receive(std::move(result)); });
    VideoEncoder::QueryCapabilities([&](auto result) { video_encoder.Receive(std::move(result)); });
    for (std::size_t i = 0; i < audio_codecs.size(); ++i) {
      AudioDecoder::QueryCapabilities(audio_codecs[i],
          [&, i](auto result) { audio_queries[i].Receive(std::move(result)); });
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    while (!audio_decoder.Ready() || !video_decoder.Ready() || !audio_encoder.Ready() || !video_encoder.Ready() ||
        !flac.Ready() || !mp3.Ready() || !opus.Ready() || !vorbis.Ready() || !alac.Ready() || !imported.Ready() ||
        !std::ranges::all_of(decoders, &Reply<VideoDecoderCapabilities>::Ready) ||
        !std::ranges::all_of(encoders, &Reply<VideoEncoderCapabilities>::Ready) ||
        !std::ranges::all_of(audio_queries, &Reply<AudioDecoderCapabilities>::Ready)) {
      Check(std::chrono::steady_clock::now() < deadline, "Capability query timed out without a UI runtime");
#ifdef __EMSCRIPTEN__
      emscripten_sleep(1);
#else
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    }
    auto ad = audio_decoder.Take(); const auto ae = audio_encoder.Take();
    const auto vd = video_decoder.Take(); const auto ve = video_encoder.Take();
    Audio(ad); Audio(ae);
    const auto xiph = vorbis.Take(), apple_lossless = alac.Take();
    Audio(xiph);
    Audio(apple_lossless);
    Check(xiph.sample_formats.size() == 2 && xiph.channel_layouts.size() == 4 &&
        apple_lossless.channel_layouts.size() == 3 && !apple_lossless.library_limits.bitrate,
        "Incorrect Vorbis or ALAC candidates");
    const auto speech = opus.Take();
    Audio(speech);
    Check(speech.sample_rates.size() == 1 && speech.sample_rates.front().value == 48000 &&
        speech.library_limits.bitrate && speech.library_limits.bitrate->maximum == 510000, "Incorrect Opus encoder bounds");
    const auto lossless = flac.Take(), lossy = mp3.Take();
    Audio(lossless); Audio(lossy);
    Check(lossless.sample_formats.size() == 2 && !lossless.library_limits.bitrate &&
          lossy.sample_rates.size() == 3 && lossy.library_limits.bitrate && lossy.library_limits.bitrate->maximum == 320000,
          "Audio encoder discovery leaked AAC constraints");
    Check(imported.Take().availability == CodecSupport::Unsupported, "AC-3 advertised a built-in decoder");
    for (std::size_t i = 0; i < pictures.size(); ++i) {
      auto decoder = decoders[i].Take();
      auto encoder = encoders[i].Take();
      Check(decoder.profiles.empty() && encoder.profiles.empty(), "Non-AVC query advertised H.264 profiles");
      Candidates(decoder.pixel_formats, decoder.availability);
      Candidates(encoder.pixel_formats, encoder.availability);
      if (pictures[i] == CodecId::Vp9 || pictures[i] == CodecId::Vp8)
        Check(encoder.pixel_formats.size() == 2 && encoder.pixel_formats.front().value == VideoPixelFormat::I420 &&
            encoder.pixel_formats.back().value == VideoPixelFormat::NV12, "Unexpected VP8/VP9 encoder layouts");
#ifdef MEDIA_TEST_VPX
      if (pictures[i] == CodecId::Vp8 || pictures[i] == CodecId::Vp9)
        Check(encoder.availability == CodecSupport::Supported && decoder.availability == CodecSupport::Supported,
            "Missing libvpx codec");
#elif defined(__APPLE__)
      if (pictures[i] == CodecId::Vp8)
        Check(encoder.availability == CodecSupport::Unsupported, "VP8 encoder was advertised without libvpx");
      if (pictures[i] == CodecId::Vp8)
        Check(decoder.availability == CodecSupport::Unsupported, "VP8 availability contradicted the Apple decoder");
#endif
      if (pictures[i] == CodecId::Hevc)
        Check(decoder.pixel_formats.back().value == VideoPixelFormat::P010 &&
              encoder.pixel_formats.back().value == VideoPixelFormat::P010, "Missing HEVC Main10 candidates");
    }
    for (auto& query : audio_queries) Audio(query.Take());
    Limits(vd.library_limits); Limits(vd.platform_limits);
    Limits(ve.library_limits); Limits(ve.platform_limits);
    Candidates(vd.pixel_formats, vd.availability); Candidates(vd.profiles, vd.availability);
    Candidates(ve.pixel_formats, ve.availability);
    Check(ae.sample_rates.size() == 2 && ae.sample_formats.size() == 1, "Query widened the AAC encoder contract");
    Check(vd.profiles.size() == 3 && ve.profiles.size() == 3, "H.264 profile candidates are incomplete");
    for (const auto& profile : ve.profiles) {
      if (profile.profile == H264Profile::Baseline)
        Check(profile.bounded_b_frames == CodecSupport::Unsupported && profile.maximum_b_frames == 0,
            "Baseline admitted a positive B-picture bound");
      if (profile.maximum_b_frames) Check(*profile.maximum_b_frames <= 16, "B-picture ceiling exceeds the adapter contract");
    }
    auto retained = ad;
    ad.sample_rates.clear();
    Check(!retained.sample_rates.empty(), "Capability snapshots share mutable candidate storage");
    std::cout << "AAC decode: " << Support(ad.availability) << "; AAC encode: " << Support(ae.availability)
        << "; H.264 decode: " << Support(vd.availability) << "; H.264 encode: " << Support(ve.availability) << '\n';
    for (const auto& profile : ve.profiles)
      std::cout << "H.264 profile " << int(profile.profile) << ": " << Support(profile.support)
          << "; no B: " << Support(profile.no_b_frames) << "; auto B: " << Support(profile.automatic_b_frames)
          << "; bounded B: " << Support(profile.bounded_b_frames) << '\n';
    std::cout << "Codec capability queries passed without Runtime or Install\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
