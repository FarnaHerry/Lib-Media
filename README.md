# Lib-Media

Lib-Media is a C++20 media library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) on Android, iOS, macOS,
Windows, Linux, and the Web. Use the platform player for file and URL playback, or work directly with tracks,
compressed packets, decoded frames, and GPU textures. Android and iOS also support photo and video selection,
album browsing, and saving to the system library.

[Installation](#installation) · [Quick start](#quick-start) · [API guide](#api-guide) · [Platform support](#platform-support) · [Examples](#examples)

## Installation

Use CMake 3.20 or later, a C++20 compiler, and the HuxerUI SDK. Load the SDK with
`find_package(HuxerUI CONFIG REQUIRED)`, then add **one** of the following calls after creating your app target.
Replace `my_app` with the target name. Both forms link `HuxerUI::Media`.

### By tag

Set `LIB_MEDIA_TAG` to a [Git tag](https://github.com/HuxerUI/Lib-Media/tags) without the `refs/tags/` prefix.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Media
    URL "https://github.com/HuxerUI/Lib-Media.git"
    TAG "${LIB_MEDIA_TAG}"
)
```

### By commit

Set `LIB_MEDIA_COMMIT` to the full 40-character SHA of the [revision](https://github.com/HuxerUI/Lib-Media/commits) you want to pin.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Media
    URL "https://github.com/HuxerUI/Lib-Media.git"
    COMMIT "${LIB_MEDIA_COMMIT}"
)
```

## Quick start

Register `huxerui::media::Install` once in your application hooks for `MediaPlayer` or `MediaLibrary`.
This example plays an HTTPS video and resumes from the current position after a pause. Put it in a
HuxerUI codegen-enabled source file. Android apps need the `android.permission.INTERNET` permission for streaming.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/media_player.h>

using namespace huxerui;
using namespace huxerui::media;

[[huxerui::composable]]
View PlayerPane() {
  auto player = UseMediaPlayer();
  auto error = UseState(std::string{});
  player.OnError([error](const MediaError& value) { error = value.message; });

  return Column {
    VideoSurface(player).With(Frame{.height = 240.0F}),
    Row {
      Button("Play").OnClick([player, error] {
        error = std::string{};
        const auto phase = player.Status().phase;
        if (phase == MediaPlaybackPhase::Empty || phase == MediaPlaybackPhase::Failed) {
          player.Prepare(MediaSource(MediaHttpSource{.url = "https://media.w3.org/2010/05/sintel/trailer.mp4"}));
        }
        if (!player.Play()) error = "Could not start playback.";
      }),
      Button("Pause").OnClick([player] { player.Pause(); }),
    }.With(Spacing(8.0F)),
    Text(error),
  };
}

View App() { return PlayerPane(); }

const Application application{
    App,
    {.application_hooks = {huxerui::media::Install}},
};
```

`Prepare()` loads the source asynchronously. Calling `Play()` during preparation starts playback when the
player is ready. For a picker result, pass the returned `FileReference` directly to `MediaSource` to retain
access to the file.

`UseMediaPlayer()` and `UseMediaLibrary()` bind their sessions to the composition. Use `MediaPlayer::Create()`
on the UI thread outside composition to keep a player across screens. Container I/O, codecs, and
`DecodedPlayback` can run without an application hook or a window.

## API guide

All public APIs are in `huxerui::media`. The [shared media types](include/huxerui/media_format.h) describe
codecs, timestamps, audio and video formats, and frames.

| Task | Entry points | Reference |
| --- | --- | --- |
| Play files, HTTP(S) streams, or HLS and prefetch media on disk | `MediaPlayer`, `VideoSurface()`, `MediaCache` | [Player and cache](include/huxerui/media_player.h) |
| Open the system picker, display an album browser, or save media | `UseMediaLibrary()`, `PickAsync()`, `MediaLibraryPicker()` | [Photo library](include/huxerui/media_library.h) · [Permissions](docs/media-library.md#availability) |
| Inspect tracks, seek, or copy packets between containers without re-encoding | `MediaDemuxer`, `MediaTrack`, `MediaMuxer` | [Container API](include/huxerui/media_container.h) · [Guide](docs/media-container.md) |
| Decode packets or encode PCM and video frames | `AudioDecoder`, `VideoDecoder`, `AudioEncoder`, `VideoEncoder` | [Codec API](include/huxerui/media_codec.h) · [Guide](docs/media-codec.md) |
| Play PCM and schedule video against the audio clock | `DecodedPlayback` | [Decoded playback](include/huxerui/media_playback.h) |
| Display a decoded frame or submit a compatible texture for encoding | `MakeExternalTexture()`, `MakeVideoFrame()` | [GPU video](docs/gpu-video.md) · [Sizing and cropping](docs/gpu-video.md#sizing-and-cropping-a-frame) |

### Formats and compatibility

File and URL playback follows the platform player's format and protocol support. For direct packet or frame
access, check container and codec support separately.

- **Containers.** Read and write MP4, M4A, fragmented MP4, MOV, Matroska, WebM, WAVE, AIFF, CAF, ADTS, Ogg,
  FLAC, and MP3. The [format matrix](docs/media-container.md#supported-combinations) lists supported tracks,
  stream and seek requirements, MPEG-TS and AVI import, Annex B streams, and subtitles.
- **Packet access.** The demuxer preserves compressed audio packets, configuration, and timestamps for
  [external decoding](docs/media-container.md#compressed-audio-import), including HE-AAC, HE-AAC v2,
  multichannel AAC, AC-3, E-AC-3, and DTS Core.
- **Decoding.** Video codecs include H.264, HEVC, VP8, VP9, AV1, and ProRes. Audio codecs include AAC-LC,
  ALAC, Opus, Vorbis, FLAC, and MP3. [Availability varies by platform](docs/media-codec.md#decoder-platform-status).
- **Encoding.** Encode video as H.264, HEVC, VP8, VP9, AV1, or ProRes and audio as AAC-LC, ALAC, Opus, Vorbis, FLAC, or MP3.
  Export [VP8 or VP9 with Opus or Vorbis](docs/media-container.md#encoding-vp8-vp9-opus-and-vorbis) in WebM or MKV,
  write Opus or Vorbis to Ogg, or save lossless ALAC to M4A or CAF.
  See [video encoder limits](docs/media-codec.md#video-encoder-platform-limits) and [optional codecs](#optional-codecs).
- **AVC and HEVC.** MP4 and MOV support the [sample entries](docs/media-container.md#sample-descriptions)
  `avc1`/`avc3` and `hvc1`/`hev1`. Use `avc3` or `hev1` when samples carry parameter sets.
  See [decoder initialization and seeking](docs/media-codec.md#avc-and-hevc-decoder-input).
- **Codec selection.** Use `QueryCapabilities(codec, completion)` to discover candidates, then `Probe()` to
  check a complete configuration, including frame storage, rate control, and acceleration preferences.
  [Capability queries](docs/media-codec.md#capability-queries) cover both encoders and decoders.

## Platform support

| Platform | File and URL playback | Platform codecs | Notes |
| --- | --- | --- | --- |
| Android | Media3 ExoPlayer | MediaCodec | API 23+. Decoded PCM playback requires API 26+. Saving to MediaStore requires Android 10+. |
| iOS | AVFoundation | AudioConverter and VideoToolbox | iOS 15+. Configure Photos usage descriptions for browsing and saving. |
| macOS | AVFoundation | AudioConverter and VideoToolbox | Supports [ProRes and ALAC](docs/media-codec.md#prores-422-and-alac). |
| Windows | Media Foundation MediaEngine | Media Foundation transforms | GPU video requires compatible D3D11 devices and transforms. |
| Linux | GTK media backend | GStreamer | Install GTK 4.14+, GStreamer 1.24+ development packages, libpulse, and the required codec plugins. |
| Web | HTML media elements | WebCodecs | Codec availability depends on the browser. Disk prefetch is unavailable. |

### Optional codecs

These CMake options default to `OFF`. Enable them when configuring your app and supply the corresponding
headers and libraries for the target architecture.

| Option | Dependency | Feature |
| --- | --- | --- |
| `HUXERUI_MEDIA_ENABLE_AOM` | libaom | [CPU AV1 encoding and decoding](docs/media-codec.md#av1) on macOS, Windows, and Linux |
| `HUXERUI_MEDIA_ENABLE_VPX` | libvpx | [CPU VP8 and VP9 encoding and decoding](docs/media-codec.md#vp8-and-vp9). Required for VP8 decoding on Apple platforms and for both encoders on Apple platforms and Windows |
| `HUXERUI_MEDIA_ENABLE_OPUS` | libopus | [Opus encoding](docs/media-codec.md#vp8-vp9-and-opus-encoding) and 5.1/7.1 Opus encoding and decoding. Required for Opus encoding on Windows |
| `HUXERUI_MEDIA_ENABLE_VORBIS_ENCODER` | libvorbisenc, libvorbis, libogg | [Vorbis encoding](docs/media-codec.md#vorbis) and decoding using one set of external Xiph libraries |
| `HUXERUI_MEDIA_ENABLE_ALAC` | libavcodec, libavutil | [Software ALAC encoding and decoding](docs/media-codec.md#prores-422-and-alac). macOS and iOS use AudioConverter by default |
| `HUXERUI_MEDIA_ENABLE_FLAC_ENCODER` | libFLAC | [FLAC encoding](docs/media-codec.md#flac-and-mp3-encoding) |
| `HUXERUI_MEDIA_ENABLE_MP3_ENCODER` | libmp3lame | [MP3 encoding](docs/media-codec.md#flac-and-mp3-encoding) |

## Examples

The [preview app](examples/preview) demonstrates [playback and photo selection](examples/preview/src/app.cpp),
[decoded audio](examples/preview/src/decoded_audio.cpp), and [video seeking and packet copy](examples/preview/src/decoded_clip.cpp).
To run the macOS example from the repository root, use the HuxerUI CLI.

```sh
huxerui run macos --example preview
```

To run the [contract tests](tests), configure the library with `-DHUXERUI_MEDIA_BUILD_TESTS=ON`, build it,
and run CTest. See [codec validation](docs/media-codec.md#validation) for platform-specific checks.

## License

Lib-Media is released under the [MIT License](LICENSE). The [bundled Vorbis and Ogg sources](third_party/README.md)
retain their [libvorbis](third_party/vorbis/COPYING) and [libogg](third_party/ogg/COPYING) licenses.
