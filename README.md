# Lib-Media

Lib-Media is a C++20 media library for [HuxerUI](https://github.com/HuxerUI/HuxerUI). It provides file and URL playback,
audio and video codecs, container I/O, synchronized playback of decoded frames, and access to the system photo library.
Applications link `HuxerUI::Media` and use the `huxerui::media` namespace.

## Integration

Use CMake 3.20 or later and load the HuxerUI SDK with `find_package(HuxerUI CONFIG REQUIRED)`. Add **one** of the
following calls after creating your application's CMake target.

### Git tag

Set `LIB_MEDIA_TAG` to an existing [Lib-Media Git tag](https://github.com/HuxerUI/Lib-Media/tags), such as a release tag.
Pass the plain tag name, for example through the CMake cache. Use the commit form below when selecting an untagged revision.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Media
    URL "https://github.com/HuxerUI/Lib-Media.git"
    TAG "${LIB_MEDIA_TAG}"
)
```

### Git commit

Use the full 40-character SHA to pin a specific revision. The example below uses a published commit. Choose the
revision that provides the APIs your application needs.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Media
    URL "https://github.com/HuxerUI/Lib-Media.git"
    COMMIT "0cf9f33125bed200563e07626cbe7ae0eb978f38"
)
```

### Local checkout

Use this form to build with a checkout beside your application.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::Media
    PATH "${CMAKE_CURRENT_SOURCE_DIR}/../Lib-Media"
)
```

## Quick start

For file or URL playback and photo-library access, register `huxerui::media::Install` once in the application's
`application_hooks`. Put composable views in a HuxerUI codegen-enabled source. Replace the file path below with
one your application can read.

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
        Button("Open and play").OnClick([player, error] {
            error = std::string{};
            if (!player.Prepare(MediaSource(File("/path/to/movie.mp4"))) || !player.Play())
                error = "Could not start playback.";
        }),
        Button("Pause").OnClick([player] { player.Pause(); }),
        Text(error),
    };
}

View App() { return PlayerPane(); }

const Application application{
    App,
    {.application_hooks = {huxerui::media::Install}},
};
```

`MediaPlayer::Create()` creates standalone sessions outside composition for player pools or cross-route handoff, while
`UseMediaPlayer()` and `UseMediaLibrary()` return handles owned by the composition and its UI thread. Run asynchronous
photo-library operations through a `TaskScope` in the owning UI context. Codec sessions, container I/O, and
`DecodedPlayback` can run without the application hook or a window.

## Capabilities

| Use case | Public API |
| --- | --- |
| Play local files, retained file references, and HTTP(S)/HLS sources | `MediaPlayer`, `MediaSource`, `VideoSurface()`. [Player API](include/huxerui/media_player.h) |
| Cache and prefetch HTTP(S) progressive or HLS media on disk | `MediaCache`, `MediaPrefetchTask`. [Player & Cache API](include/huxerui/media_player.h) |
| Select, browse, preview, or save photos and videos on Android and iOS | `MediaLibrary`, `SystemMediaPickerOptions`, `MediaLibraryPicker()`. [Photo-library guide](docs/media-library.md) |
| Read, seek, or write media tracks and packets | `MediaDemuxer`, `MediaMuxer`, `MediaTrack`, `ContainerPacket`. [Container guide](docs/media-container.md) |
| Encode or decode audio and video | `AudioDecoder`, `AudioEncoder`, `VideoDecoder`, `VideoEncoder`. [Codec guide](docs/media-codec.md) |
| Play PCM audio and schedule decoded video against the audio clock | `DecodedPlayback`. [Decoded playback API](include/huxerui/media_playback.h) |
| Display, process, or encode supported platform frames and extract thumbnails | `MakeExternalTexture()`, `MakeVideoFrame()`. [GPU video](docs/gpu-video.md) · [Timeline thumbnails](docs/timeline-thumbnail-extraction.md) |

Container support includes MP4/M4A/fMP4, MOV, Matroska, WebM, the WAVE family, AIFF, CAF, ADTS, Ogg, FLAC, and
MP3. The container guide lists readable and writable codec combinations, MPEG-TS and AVI import, and subtitle
mappings. Readers can retain compressed packets and configurations for external decoding, including HE-AAC,
HE-AAC v2, multichannel AAC, AC-3, E-AC-3, and DTS Core. Check demuxer and decoder support separately.
[Supported combinations](docs/media-container.md#supported-combinations) · [Compressed audio import](docs/media-container.md#compressed-audio-import)

Use codec capability queries to discover candidates and `Probe()` to check a complete configuration before creating
a session. The codec guide lists platform and profile limits for H.264, HEVC, VP8/VP9, AV1, ProRes, AAC-LC, ALAC,
Opus, Vorbis, FLAC, and MP3. [Capability queries](docs/media-codec.md#capability-queries)

## Platform support

| Platform | File and URL playback | Photo-library access | Codec backends |
| --- | --- | --- | --- |
| Android | Media3 ExoPlayer | System picker, album browser, and MediaStore saving | MediaCodec |
| iOS | AVFoundation | System picker, album browser, and Photos saving | AudioConverter and VideoToolbox |
| macOS | AVFoundation | — | AudioConverter and VideoToolbox |
| Windows | Media Foundation MediaEngine | — | Media Foundation transforms |
| Linux | GTK media backend | — | GStreamer with codec plugins |
| Web | HTML media elements | — | WebCodecs |

File and URL playback follows the platform player's format and protocol support. Android builds require API 23 or
later, and decoded PCM playback uses AAudio on API 26 or later. Linux builds require GTK 4.14+, GStreamer 1.24+
development packages, and libpulse. Web codec sessions require browser support for the requested configuration.
[Photo-library availability](docs/media-library.md#availability) · [Codec platform support](docs/media-codec.md#decoder-platform-status)

## Preview

The [preview app](examples/preview) demonstrates file and URL playback, system photo selection and saving,
decoded audio and video preview, seek, and packet copy. From a Lib-Media checkout, run it for a platform supported
by your SDK and host toolchain. For example, on macOS:

```sh
cd examples/preview
huxerui run macos --config debug
```

### Automated and device checks

Build and run the native test suite from the library root with the installed SDK:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_MEDIA_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

Device and browser checks depend on the platform and codec configuration. See the
[codec validation guide](docs/media-codec.md#validation), [photo-library validation](docs/media-library.md#preview-and-validation),
and [roadmap](docs/media-roadmap.md) for coverage and acceptance cases.

## License

Lib-Media is distributed under the [MIT License](LICENSE).
