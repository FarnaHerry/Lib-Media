# Media codecs

`<huxerui/media_format.h>` and `<huxerui/media_codec.h>` provide the headless codec primitives for
[codec issue #20](https://github.com/HuxerUI/HuxerUI/issues/20). Link `HuxerUI::Media` with the installed public SDK.
No `Install()`, View, Runtime, window, or application Task is needed. Existing MediaPlayer and photo-library APIs are unchanged.

This guide covers AAC-LC, ALAC, Opus, Vorbis, FLAC, and MP3 decoded to CPU PCM, and AVC, HEVC, VP8, VP9, and AV1 decoded to video frames.
macOS supports progressive ProRes 422 and 4444. Compatible iOS devices support standard ProRes 422. Both platforms include an AudioConverter backend for ALAC.
The same header provides `AudioEncoder` for AAC-LC, ALAC, Opus, Vorbis, FLAC, and MP3, and `VideoEncoder` for H.264, HEVC, VP8,
VP9, AV1, and macOS ProRes. Some codecs require [optional dependencies](../README.md#optional-codecs). Codec sessions do not
demux MP4, load URLs/files, play PCM, or publish textures. A source/demuxer owns packet extraction;
[decoded-input playback #102](https://github.com/HuxerUI/HuxerUI/issues/102) is an independent consumer.

`VideoDecoderConfig::codec` and `AudioDecoderConfig::codec` use `CodecId` from `<huxerui/media_format.h>`.
They default to H.264 and AAC respectively. When reading from a container, use the codec and initialization
data from the `MediaSampleDescription` selected by `TrackDecodeStart`. Audio also uses the sample rate and
channel layout. [Container read and seek](media-container.md#read-and-seek)

### AVC and HEVC decoder input

Pass the track's `avcC` or `hvcC` record and one complete length-prefixed picture per packet. The record
declares the NAL length width. The [container layer](media-container.md#sample-descriptions) retains the
original sample entry and bytes. A decoder works on its own copy.

- Start AVC with a marked IDR. HEVC also accepts marked CRA and BLA pictures. At CRA or BLA startup,
  submit leading pictures in decode order. RASL pictures that need the previous GOP produce no output.
  Continuous decoding through a CRA preserves these pictures.
- If a record omits parameter sets, the first marked picture must supply the missing sets before its slices.
  `Create()` defers platform opening until then. `Probe()` needs a complete record and reports `Unsupported`
  for this deferred case. A seek or reset starts from the original record again.
- Repeated sets are stripped from the private copy. Changes are matched by NAL type and parameter set ID.
  A change requires a marked random-access picture within the configured geometry and output depth.
  The previous decoder drains before replacement. No intermediate end-of-stream event reaches the caller.
  Parameter sets and the assembled record are bounded to 64 KiB. After a seek, supply a point that
  contains or references all required sets in its description.

Use `CodecId::Hevc` for single-layer Main or Main10. Request NV12 or I420 for Main and P010 for Main10.
P010 stores ten-bit samples in the upper bits of little-endian 16-bit words. The SDR example converts
BT.601/BT.709 frames and applies container rotation. See the [HEVC matrix](#hevc) for backend and CPU layouts.

## Implementation layout

The public declarations remain in [`media_codec.h`](../include/huxerui/media_codec.h). Decoder and encoder
implementations use separate translation units, so decoder consumers do not acquire an encoder dependency.

| Files | Responsibility |
| --- | --- |
| [`src/codec/media_codec_decoder.cpp`](../src/codec/media_codec_decoder.cpp) | Public `AudioDecoder` and `VideoDecoder` handles and probes |
| [`src/codec/media_codec_encoder.cpp`](../src/codec/media_codec_encoder.cpp) | Public `AudioEncoder` and `VideoEncoder` handles and probes |
| [`src/codec/media_codec_capabilities.cpp`](../src/codec/media_codec_capabilities.cpp), [`capabilities.h/.cpp`](../src/codec/capabilities.h) | Four typed public queries, initial library constraints, and one-shot discovery scheduling |
| [`src/codec/common.h`](../src/codec/common.h), [`common.cpp`](../src/codec/common.cpp) | Shared codec errors, owned byte storage, and AAC/AVC initialization parsing |
| [`src/execution/executor.h`](../src/execution/executor.h), [`executor.cpp`](../src/execution/executor.cpp) | Workers and event-loop scheduling shared by codec and decoded playback sessions |
| [`src/codec/decoder/`](../src/codec/decoder) | Decoder `backend.h`, paired `format.h/.cpp`, `copy.h/.cpp`, and `session.h/.cpp` |
| [`src/codec/encoder/`](../src/codec/encoder) | Audio/video encoder `backend.h`, paired `format.h/.cpp` and `session.h/.cpp` |
| [`platform/`](../platform) | `media_codec_decoder_<platform>.cpp/.mm`, `media_codec_encoder_<platform>.cpp/.mm`, and `media_codec_capabilities_<platform>.cpp/.mm` implement the selected backend contracts |
| [`platform/web/`](../platform/web) | `media_codec_decoder.js`, `media_codec_encoder.js`, and `media_codec_capabilities.js` implement the corresponding browser bridges |

Backend headers declare platform interfaces; the selected platform source defines their factories. Format validation
and frame-copy declarations have matching implementation files. Encoder code depends on common initialization utilities rather
than decoder internals. iOS and macOS keep independent platform implementations.

## Capability queries

`AudioDecoder`, `VideoDecoder`, `AudioEncoder`, and `VideoEncoder` each provide a static asynchronous
`QueryCapabilities(codec, completion)` with a typed result. Omitting the codec selects AAC-LC for audio
or H.264 for video. Only H.264 populates the profile list. Use `Probe()` for the actual configuration.

| Query | Evidence |
| --- | --- |
| AAC-LC and H.264 | Adapter discovery as described below |
| HEVC, VP8, VP9, AV1 and ProRes video | A representative CPU configuration for an implemented direction. Only the tested pixel format gains positive evidence. |
| Opus, FLAC, MP3 and ALAC decoding | A 48 kHz stereo reference, plus known multichannel layouts when a software backend is present |
| Opus encoding | A 48 kHz interleaved S16 stereo configuration at 96 kbit/s. The actual stream must supply a usable pre-skip. |
| Vorbis and ALAC encoding | A 48 kHz interleaved S16 stereo probe. Check the concrete channel layout and Vorbis target bitrate with `Probe()`. |
| Vorbis decoding, FLAC and MP3 encoding | Availability and input or output candidates from the compiled software backend |
| AC-3, E-AC-3 and DTS decoding | Compressed import only. Built-in decoding reports `Unsupported`. |

A failed reference configuration leaves other combinations unknown. Missing optional encoders and
statically unsupported mappings report `Unsupported`. A successful query can therefore represent an
unavailable codec.

```cpp
VideoEncoder::QueryCapabilities([](CodecResult<VideoEncoderCapabilities> result) {
  if (!result.Succeeded()) {
    ReportError(result.Error());
    return;
  }
  const auto capabilities = std::move(result).Value();
  PrepareVideoEncoderChoices(capabilities);
});
```

`ReportError` and `PrepareVideoEncoderChoices` are application functions. Native completion runs after the query's
worker, temporary platform objects, and thread-local cleanup have finished. Web completion is asynchronous on the
creating event loop. Neither path needs a window, Runtime, or `Install()`; applications marshal UI updates themselves
and keep callback captures alive. No session callback, wakeup, or output queue is involved.

- `Supported` means the adapter admits an option, a matching component advertises it, or a reference configuration
  establishes positive evidence. Independent fields do not guarantee that their complete combination will work.
- `Unsupported` means the adapter rejects the option or the required platform facility is definitely absent.
  A successfully returned snapshot can report unavailable codecs; discovery errors use a failed `CodecResult`.
- `Unknown` means discovery cannot decide. It does not disable a later concrete `Probe()`.
- `library_limits` contains fixed validation/adapter constraints. `platform_limits` contains only reported platform
  bounds. Empty optionals stay unknown; no library maximum is presented as a device maximum. Intervals are bounds,
  may contain holes, and can depend on other settings; discrete candidates and complete probes remain necessary.
- `hardware_acceleration` reports whether this adapter can use hardware for some configuration when reliably known.
  A video session can express an acceleration preference. The actual implementation depends on the complete configuration.
- Video encoder profiles expose `no_b_frames`, `automatic_b_frames`, and `bounded_b_frames` separately.
  `maximum_b_frames = 0` means no positive numeric bound is usable; an empty value means the ceiling is unknown.
  A supported automatic policy neither requires B pictures nor implies numeric control.

Query to prepare choices, call `Probe(config, completion)` with the selected combination, then `Create(config)`.
Neither discovery nor Probe reserves resources. Stream validity and decode-time CPU output negotiation are still
checked during processing. Snapshots own their candidate vectors and can outlive the query independently.

| Platform | Discovery evidence and limits |
| --- | --- |
| Windows | The same synchronous system MFT CLSIDs used by sessions; advertised media types, ICodecAPI values/defaults and parameter ranges. Missing metadata remains unknown; no third-party or asynchronous MFT enumeration. |
| Linux | Required installed pipeline elements, the decoder selected by the existing factory-rank/filter rule, or the exact avenc_aac/x264enc encoder; static pad caps and property ranges. No GTK initialization or plugin installation. |
| Android | The component chosen by NDK MediaCodec; API 36 metadata is loaded dynamically when available. Older systems retain unknown detailed limits; the library minimum remains API 23 and video encoding still requires API 28. A Baseline session can retry the system software encoder if the first component rejects configuration. No Activity or JNI requirement. |
| iOS | AudioToolbox format lists/encode ranges, VideoToolbox encoder discovery, hardware decoder discovery, and positive encoder profile/control checks using small reference sessions. Software-only decoder availability and unreported limits remain unknown. |
| macOS | An independent platform implementation using AudioToolbox/VideoToolbox discovery with the same conservative evidence rules. |
| Web | Four AAC or three H.264 reference configuration checks on the owning event loop. Failed/rejected reference checks remain unknown; missing required APIs are unsupported. Global numeric limits and hardware use are unknown. |

Apple/Web reference-session or configuration dimensions are not published as platform size limits. Apple cannot
enforce positive numeric B bounds, and Web cannot enforce numeric Main/High B bounds; discovery reflects those
existing adapter restrictions. Platform compilation and runtime validation are recorded separately below.

## Decoder platform status

| Platform | AAC/H.264 adapters | AAC/H.264 validation |
| --- | --- | --- |
| Android API 23+ | NDK MediaCodec, no Activity/JNI requirement; standard CPU I420/NV12 buffers | AAC/AVC fixtures ran on a Huawei Android 12 device; full preview builds for arm64/x86_64 |
| macOS | AudioConverter for AAC and VideoToolbox with CoreMedia for H.264 | Headless AAC/AVC fixture tests on Apple Silicon and a full preview build |
| iOS 15+ | AudioConverter for AAC and VideoToolbox with CoreMedia for H.264 | Simulator preview build and AAC/AVC fixture tests. Device decoding remains unvalidated. |
| Windows | System synchronous Media Foundation AAC/H.264 transforms, COM/MF owned on the codec worker | Windows 11 installed-SDK builds and platform AAC/AVC fixtures, including the longer synchronization fixtures with tight output pools |
| Linux | GStreamer appsrc/parser/installed decoder/converter/appsink pipeline | Headless installed-SDK tests on Ubuntu 24.04 under WSL with GStreamer 1.24.2, including the longer AAC/AVC synchronization fixtures and appsrc backpressure |
| Web | WebCodecs on the owning JS event loop | Full WASM build and real Chrome C++ decoder/bridge fixture tests; simulated late probe/copy/flush retirement tests |

### VP8 and VP9

Submit complete VP8 frames or VP9 profile 0 frames or superframes from WebM or Matroska. VP8 leaves
`initialization_data` empty. VP9 accepts the optional codec feature metadata from the sample description.
Creation and reset require a key-marked packet beginning with a key frame. Reference-only packets update the
decoder without reserving an output frame. On Web, queued decode requests hold their input item and byte credits
until WebCodecs dequeues them, including requests that produce no picture. Each VP9 superframe can present up to one picture.
[VP9 codec feature metadata](https://www.webmproject.org/docs/container/#vp9-codec-feature-metadata-codecprivate)

Use NV12 or I420 for eight-bit CPU output. Probe the concrete codec, coded dimensions, and storage with
`VideoDecoder::Probe()`. WebCodecs requests a level that covers the coded dimensions and any declared VP9
level. The browser and the installed decoder determine which configurations can run.
[VP8 WebCodecs registration](https://www.w3.org/TR/webcodecs-vp8-codec-registration/) ·
[VP9 WebCodecs registration](https://www.w3.org/TR/webcodecs-vp9-codec-registration/)

| Platform | VP8 | VP9 profile 0 | Validation |
| --- | --- | --- | --- |
| Android | MediaCodec VP8 | MediaCodec VP9 | Android 12 hardware passed CPU decode, exact PTS after reset, synchronized preview, repeated seeks, and WebM/MKV packet-copy readback. |
| macOS | Optional libvpx | VideoToolbox hardware or optional libvpx, CPU output | Apple Silicon passed CPU decode, reset, and VP9/Opus preview and seek without Cues at 320×240. VideoToolbox rejected the 64×48 fixture on the same host. |
| iOS | Optional libvpx | VideoToolbox hardware or optional libvpx, CPU output | Simulator build and packet copy passed. Its VP9 probe reported unavailable. Physical-device decoding awaits validation. |
| Windows | Synchronous Media Foundation VP80 transform | Synchronous Media Foundation VP90 transform | Decoder and test sources cross-compiled for x64 and ARM64. Runtime validation requires an installed decoder that negotiates NV12 output. |
| Linux | Installed GStreamer VP8 decoder | Installed GStreamer VP9 decoder | CPU output through `videoconvert`. Linux runtime validation pending. |
| Web | WebCodecs `vp8` | WebCodecs `vp09` | Chrome WASM preview, repeated seeks, WebM/MKV packet-copy readback, and stalled reference packet backpressure. |

With `HUXERUI_MEDIA_ENABLE_VPX=ON`, automatic and software-preferred CPU decoding use libvpx on all six
targets. `PreferHardware` selects the platform path where implemented. Apple VP8 always uses libvpx.
Android and Web can also request platform frame storage for compatible decoder configurations.
The software decoder copies visible I420 or NV12 rows into retained frames and consumes reference-only
packets without emitting a picture.
Matroska/WebM packet copy and seek use the shared C++ container implementation on all six platforms.
[Container format mappings](media-container.md#supported-combinations)

### VP8, VP9, and Opus encoding

Select `CodecId::Vp8` or `CodecId::Vp9` in `VideoEncoderConfig` and `CodecId::Opus` in `AudioEncoderConfig`.
Use the codec-specific `QueryCapabilities()` overload, then `Probe()` with the intended settings.
The platform can still reject a stream during output negotiation.

| Platform | VP8 and VP9 profile 0 | Opus mono/stereo |
| --- | --- | --- |
| Android | MediaCodec `video/x-vnd.on2.vp8` or `video/x-vnd.on2.vp9`, API 28+ with a compatible byte-buffer encoder | MediaCodec `audio/opus` with OpusHead in the output format or codec config buffer |
| iOS | libvpx built for the device or simulator SDK | AudioConverter with reported leading frames |
| macOS | libvpx | AudioConverter with reported leading frames |
| Windows | libvpx | libopus |
| Linux | GStreamer `vp8enc` or `vp9enc` with `videoconvert` | GStreamer `opusenc` with the OpusHead stream header |
| Web | WebCodecs VideoEncoder with `vp8` or 8-bit `vp09.00` | WebCodecs AudioEncoder with raw Opus packets and OpusHead in `decoderConfig.description` |

Set `HUXERUI_MEDIA_ENABLE_VPX=ON` or `HUXERUI_MEDIA_ENABLE_OPUS=ON` to select the corresponding
software encoder at build time, including on systems with a platform encoder. Both options default to off.
Supply target-compatible headers and libraries through the toolchain or the `MEDIA_VPX_INCLUDE_DIR` and
`MEDIA_VPX_LIBRARY`, or `MEDIA_OPUS_INCLUDE_DIR` and `MEDIA_OPUS_LIBRARY`, cache entries.
libvpx must include both encoders and decoders. libopus also enables Opus mapping family one decoding.

VP8 and VP9 accept CPU I420 or NV12, even dimensions, and 8-bit SDR. Keep `max_b_frames` at zero or unset and
omit `peak_bitrate`. Each packet represents one visible picture. The format has empty initialization data.
Packet PTS and DTS both retain the original input PTS, including fractional frame intervals. The encoder reads
the key frame flag from the coded picture header. Use that flag for WebM and Matroska sync samples and Cues.
[VP9 levels](https://www.webmproject.org/vp9/levels/)

Opus accepts interleaved S16 at 48 kHz with a total target of 6–510 kbit/s, subject to the backend's limits.
Mono and stereo use a 19-byte family zero OpusHead. With libopus, `Surround51Back` and `Surround71` use
mapping family one. Input PCM follows WAVE order. The encoder reorders the channels and records the stream
counts, coupled streams, channel map, and actual encoder delay in OpusHead. Keep that header intact.
Submit contiguous PCM in arbitrary chunk sizes. Each output packet covers 960 samples per channel (20 ms).
A missing or invalid header or unavailable delay fails the stream. The library never estimates pre-skip
from the first platform timestamp. On the 48 kHz clock, packet `i` starts at
`input_start + i * 960 - priming_samples`. The first PTS can be negative.

After `Finish()`, the encoder excludes whole packets beyond the audible interval. The summary reports
`padding_samples = encoded_samples - priming_samples - input_samples`. Hold the last packet until the
summary arrives to write its [trailing trim](media-container.md#encoding-vp8-vp9-opus-and-vorbis).
The [round-trip test](../tests/vp9_opus.cpp) exercises partial and complete blocks, a nonzero input
origin, fractional video PTS, key frame requests, and packet-level readback. Run `media_vp9_opus_tests`
with an optional fresh output directory to retain the files for independent decoding. On Web, serve
`vp9_opus_wasm.html` with the generated JS and WASM files on localhost or HTTPS.

### AV1

Set `VideoDecoderConfig::codec` to `CodecId::Av1`. Pass the AV1 configuration record from the sample description
and submit one low-overhead temporal unit per packet. A marked key packet carries its sequence header before a
displayed key frame. Sequence headers may repeat within the temporal unit. Each temporal unit can present at most
one picture. Hidden frames update decoder references.
The decoder supports one spatial layer and SDR Main 4:2:0. Use CPU NV12 or I420 for eight-bit streams
and P010 for ten-bit streams. Depth support depends on the decoder.
Use `Probe()` with the actual configuration.

| Platform | Decoder |
| --- | --- |
| Android | MediaCodec `video/av01` with the configuration record as codec-specific data |
| iOS and macOS | Independent VideoToolbox adapters with `av1C` and hardware capability checks |
| Windows | Installed synchronous Media Foundation transform for `AV01` |
| Linux | GStreamer `av1parse` and an installed compatible decoder |
| Web | WebCodecs `av01` with the record's level and tier and in-band sequence headers |

On macOS, Windows, and Linux, configure `-DHUXERUI_MEDIA_ENABLE_AOM=ON` with a target-compatible libaom
installation to enable CPU AV1 encoding and decoding. Use I420 or NV12 for Main 8 and P010 for Main 10.
The encoder emits one low-overhead temporal unit per picture, with no reordering and a separate AV1
configuration record. The macOS regression checks both depths through fMP4 muxing, seeking, and decoding.
The Chrome WASM preview regression covers eight-bit WebM, MKV, and regular MP4.
[AV1 in MP4](https://aomediacodec.github.io/av1-isobmff/) · [WebCodecs AV1 registration](https://www.w3.org/TR/webcodecs-av1-codec-registration/)

### ProRes 422 and ALAC

On macOS, set `VideoDecoderConfig::codec` to `CodecId::ProRes` for a progressive 422 Proxy (`apco`), LT (`apcs`),
422 (`apcn`), HQ (`apch`), 4444 (`ap4h`), or 4444 XQ (`ap4x`) track. Pass the MOV sample entry as
`prores_sample_entry`. An empty entry selects standard 422. On compatible iOS devices, use standard 422. Supply the
exact coded width and height and leave initialization data empty. Submit one complete, independently decodable frame
per packet and mark the first packet after creation or reset. CPU output supports I420 or NV12 at eight bits and
P010 at ten bits, all with 4:2:0 chroma. Frames uses P010 for SDR preview and clocks playback against the MOV's
packed mono or stereo LPCM, applying presentation edits.
[ProRes bitstream specification](https://pub.smpte.org/pub/rdd36/rdd36-2022.pdf) · [VideoToolbox codec type](https://developer.apple.com/documentation/coremedia/kcmvideocodectype_appleprores422)

For ten-bit 4:2:2 frame transfer on macOS, request `VideoPixelFormat::P210` from the decoder. P210 uses a Y plane and
interleaved U/V pairs with the ten-bit values in the high bits of little-endian 16-bit words. Both planes have the
full coded height. Use the frame's strides to address rows. At even coded dimensions each tightly packed plane
takes two bytes per luma pixel. Size the decoder's output reservation for that geometry.
[Core Video ten-bit 4:2:2 layout](https://developer.apple.com/documentation/corevideo/kcvpixelformattype_422ypcbcr10biplanarvideorange)

For 4444 frame transfer, request `VideoPixelFormat::Ayuv16`. Each packed pixel has four little-endian 16-bit
words in A, Y, U, V order. Alpha uses the full range and YUV uses video range. A source without alpha decodes
with fully opaque alpha. The Frames example uses P010 for SDR display.

On macOS, set `VideoEncoderConfig::codec = CodecId::ProRes` and supply the desired MOV sample entry.
Use CPU P210 for 422 profiles and CPU Ayuv16 for 4444 profiles. Supply even dimensions, a full visible
rectangle, square pixels, and video-range samples. The 4444 path uses VideoToolbox software encoding to
preserve packed 16-bit alpha. The queue keeps one eight-byte-per-pixel plane for 4444 and XQ. An unsupported
`ExpectedFrameRate` hint does not prevent ProRes creation. Picture timing comes from submitted PTS and duration. Each packet is an independent picture with matching PTS and DTS and an empty
initialization record. Pass `VideoEncodeFormat::sample_entry` and `PacketFraming::CodecPacket` to the MOV
writer. Size `max_packet_bytes` for the largest picture and leave room for at least two packet reservations.
[MOV encoding](media-container.md#sample-descriptions) · [Apple ProRes](https://www.apple.com/final-cut-pro/docs/Apple_ProRes.pdf)

Set `AudioDecoderConfig::codec` to `CodecId::Alac` and pass the sample description's 24-byte `ALACSpecificConfig`.
Choose S16 or F32 PCM with the source sample rate and mono, stereo, or 5.1 back layout. The decoder emits the actual sample
count for each complete access unit, including a shorter final packet with leading data stream or fill elements.
M4A and CAF use the same decoder configuration. Apply container edits when presenting PCM or seeking
into a trimmed stream. [CAF and M4A packet copy](media-container.md#aiff-and-caf)
The preview uses interleaved S16 playback. WAV export uses F32 for ALAC and packed PCM sources.
[AudioConverter decoding](https://developer.apple.com/documentation/audiotoolbox/encoding-and-decoding-audio) · [ALAC configuration](https://github.com/macosforge/alac/blob/master/ALACMagicCookieDescription.txt)

For lossless encoding, select `CodecId::Alac` and submit interleaved S16 at 8–192 kHz. The bitrate field
is ignored. Mono, stereo, and `Surround51Back` are supported. The encoder accepts arbitrary input chunks
and emits independent packets of up to 4096 samples. The final packet retains its actual length.
Both trim counts are zero. Write the 24-byte configuration and exact packet durations to regular or
fast-start M4A or to CAF. The API presents 5.1 PCM in WAVE order and maps the center-first ALAC order
inside the backend. ALAC 7.1 wide has different speaker positions from `Surround71` and is unsupported.

macOS and iOS use AudioConverter by default. All six targets can opt into a software backend with
`HUXERUI_MEDIA_ENABLE_ALAC=ON` and a target build of FFmpeg 5.1 or later. Provide libavcodec with the
ALAC encoder and decoder enabled, plus libavutil. CMake can reuse an existing `HuxerFFmpeg::avcodec`
target or use `MEDIA_ALAC_INCLUDE_DIR`, `MEDIA_ALAC_CODEC_LIBRARY`, and `MEDIA_ALAC_UTIL_LIBRARY`.
A reduced FFmpeg build can omit either direction. Apple platforms fall back to AudioConverter for a
missing direction. Other platforms report a missing codec through `Probe()`. This option affects only ALAC.

Use `Probe()` with the concrete configuration. The macOS integration cases preview and seek each 422 profile with
LPCM, then decode HQ to P210, encode standard 422, and write a MOV with the source LPCM. AVFoundation independently
reads every video interval and PCM sample and decodes a pattern with distinct adjacent chroma rows. The exported MOV
also passes repeated seeks on the LPCM clock. The iOS 26.5 Simulator returned `Unsupported` for ProRes decoder
creation. ProRes preview from an iPhone camera file requires device acceptance. macOS and the iOS Simulator cover
ALAC playback, repeated seeks, and F32 WAV readback for M4A and CAF with a short final packet and CAF trim.

### Vorbis

The shared software decoder uses the bundled Xiph Vorbis synthesis library by default on all six targets. Use
`CodecId::Vorbis`, the three Xiph-laced headers from the sample description, and the source sample
rate and matching layout. Mono, stereo, 5.1 back, and 7.1 decode to PCM in WAVE speaker order.
`Probe()` validates the actual configuration. The first accepted packet
after opening or resetting initializes the overlap and emits no PCM. Each following packet emits at most
one PCM block with its submitted PTS. Pass the decode-start packet returned by the demuxer after a seek.
[Vorbis container mapping](media-container.md#vorbis) · [Bundled sources](../third_party/README.md)

To encode, enable `HUXERUI_MEDIA_ENABLE_VORBIS_ENCODER` and supply libvorbisenc, libvorbis, and libogg
for the target. This replaces the bundled decoder sources in that build, so only one copy of Xiph code
is linked. Select `CodecId::Vorbis` and submit interleaved S16 or finite F32 in mono, stereo,
`Surround51Back`, or `Surround71` order. The nominal bitrate and sample rate must be accepted together
by libvorbisenc. Use `Probe()` for the combination. The library accepts sample rates from 8 to 192 kHz.

The first audio packet primes the overlap window and has zero duration. Keep it and the next packet at
the same PTS. Later durations use the two adjacent block sizes. The session reserves output space per
packet, so a single PCM submission can yield several packets under backpressure. Preserve the three
Xiph-laced headers and write `AudioEncodeSummary::padding_samples` as the final packet's positive
`discard_padding` in the source sample clock. The Ogg writer converts this to the final granule position.

### Audio encoder bitrates

AAC-LC and Opus use `AudioEncoderConfig::bitrate` as a target in bits per second. Adapters accept an adjusted
rate when the platform preserves the codec, sample rate, channel count and initialization data. A platform
can reject a target at configuration time. The Windows system AAC encoder accepts 96, 128, 160 or 192 kbit/s.
FLAC ignores the target. MP3 requires a standard CBR value.

### FLAC and MP3 encoding

Set `AudioEncoderConfig::codec` to `CodecId::Flac` or `CodecId::Mp3`. Both use the same `AudioEncoder`
queue, drain, reset, and cleanup contract as AAC-LC. Use `Probe()` for the selected configuration.
`AudioEncoder::QueryCapabilities()` continues to describe AAC-LC.

| Codec | PCM input | Output |
| --- | --- | --- |
| FLAC | Interleaved S16 or F32 at 8–192 kHz within the FLAC Streamable Subset, mono, stereo, 5.1 back, 5.1 side, or 7.1 | One native FLAC frame per packet and a 34-byte STREAMINFO description. S16 is preserved exactly. F32 is rounded to signed 24-bit PCM with saturation. The final block retains its actual sample count. |
| MP3 | Interleaved S16 mono/stereo at 32, 44.1, or 48 kHz | One MPEG-1 Layer III frame per packet. `bitrate` selects a standard CBR rate from 32 to 320 kbit/s. The summary carries the encoder delay and tail padding. |

FLAC rates above 65535 Hz must be multiples of 10 Hz. Unsupported sample rates are rejected during configuration validation.

Set `-DHUXERUI_MEDIA_ENABLE_FLAC_ENCODER=ON` and/or `-DHUXERUI_MEDIA_ENABLE_MP3_ENCODER=ON`
and supply libFLAC or libmp3lame for the target architecture, SDK, and deployment version.
Both options default to off. The FLAC option can use the dependency's CMake target `FLAC::FLAC`.
To provide libraries explicitly, set `MEDIA_FLAC_ENCODER_INCLUDE_DIR` and `MEDIA_FLAC_ENCODER_LIBRARY`
or `MEDIA_MP3_ENCODER_INCLUDE_DIR` and `MEDIA_MP3_ENCODER_LIBRARY`. Explicit library paths must provide
their link dependencies. A standalone libFLAC static build can disable its Ogg integration.
For static libFLAC on Windows, use `FLAC::FLAC` so the target propagates `FLAC__NO_DLL`.

The software backends use the same code on all targets. Android and iOS link libraries for the corresponding
ABI or SDK. Web links Emscripten builds of both libraries into the WASM module. Configure Windows and Linux
with libraries built for the chosen compiler and architecture.

| Platform | Verification |
| --- | --- |
| macOS | Both encoders ran through file write and readback. Independent tools checked FLAC integrity and MP3 gapless output. |
| iOS | Both encoders ran through file write and readback on the arm64 simulator. |
| Android | The arm64-v8a test executable linked with both backends. |
| Web | Both software encoders ran in Chrome via WASM. |
| Windows and Linux | The same backends can be configured with target libraries. Native verification is pending. |

Use the encoder's `AudioEncodeFormat` to construct the track description and pass packets to the native
FLAC or MP3 writer. [Writing newly encoded audio](media-container.md#writing-newly-encoded-flac-and-mp3)

### Opus, FLAC, and MP3

| Platform | Opus | FLAC | MP3 | Validation for this batch |
| --- | --- | --- | --- | --- |
| macOS | AudioConverter | AudioConverter | AudioConverter | Native decode, PCM preview, repeated seeks, and WAV readback on Apple Silicon |
| Android API 23+ | NDK MediaCodec | NDK MediaCodec | NDK MediaCodec | Huawei Android 12 device passed file selection, PCM preview, repeated seeks, and WAV readback. PCM preview uses AAudio on API 26+. |
| iOS 15+ | AudioConverter | AudioConverter | AudioConverter | Native packet decode on iOS Simulator. Physical device playback remains pending. |
| Windows | Synchronous Media Foundation | Synchronous Media Foundation | Synchronous Media Foundation | Windows 11 passed exact packet PTS and PCM counts after drain and reset, repeated preview seeks, and WAV readback. |
| Linux | GStreamer `audio/x-opus` | GStreamer `audio/x-flac` | GStreamer `audio/mpeg` Layer III | Ubuntu 24.04 under WSL passed packet decode and reset, repeated preview seeks, and WAV readback with the installed plugins. |
| Web | WebCodecs `opus` | WebCodecs `flac` | WebCodecs `mp3` | Chrome ran the WASM preview, repeated seeks, and WAV export and save. Runtime support depends on the browser. |

The container mappings, metadata, and packet-copy paths are independent of the platform decoder. Use
`Probe(config, completion)` to check the selected stream configuration on the running platform.

Availability depends on the requested configuration and installed platform media components. `Probe(config, completion)`
initializes, negotiates, and releases a decoder asynchronously. Probe success is neither a resource reservation nor a
promise that a subsequent access unit is valid. Decode-time output negotiation can still fail. Config callbacks are not
used by Probe. A desktop or mobile probe uses its own worker and dispatches completion after it exits. Web dispatches
completion on the owning event loop. There is no UI dispatcher.

Windows uses synchronous Media Foundation decoders. The AVC transform uses `MF_LOW_LATENCY` to bound startup buffering.
The backend bounds CPU copies by the larger of four configured frames and 64 KiB. Separate FLAC and Opus scratch limits
accommodate the transforms' maximum working buffers. Normalized output still uses the configured single-frame reservation.
AAC and Opus check PCM size and the next submitted PTS, with a tolerance of one 100 ns Media Foundation tick. FLAC
associates decoded blocks with the submitted frame order and sample counts. MP3 reassembles PCM at packet boundaries and
drains the final synthesis samples at end of stream. The decoder returns the original packet timestamps in all cases.
Android rejects opaque/vendor CPU layouts it cannot interpret safely. Apple/Android/Web actual fixture tests do not
validate every hardware model or supported profile/level. Discovery reports hardware facts only where reliably known;
session implementation identity and hardware selection remain unexposed.

Linux builds require GStreamer app/audio/video development packages 1.24+. Decoding uses the installed plugins for
the configured codec. Lib-Media leaves plugin installation to the host. GTK is a dependency of the playback target.
The codec adapter runs without a display connection and checks appsrc item and byte capacity before each
nonblocking push so the codec worker can continue draining appsink. GStreamer is not globally deinitialized on close.

Web requires WebCodecs and the browser's codec support, normally in a secure context. All session methods run on the
creating event loop; callers on other workers must marshal commands. Keep the owning worker/WASM module alive through
cleanup and final callback dispatch. There is no blocking proxy to another event loop.

For WebCodecs AAC-LC, packet timestamps retain the browser's timing on the input sample clock.
`AudioEncodeSummary` reports the input and coded sample counts with both trim values absent.
An application with independently known trim can align the packet timeline before writing and pass
the leading and trailing sample counts to `EndTrack()` for regular or fast-start MP4.

## Configuration and values

- AAC decoding takes raw AAC-LC access units with mono/stereo PCM, 1024 samples per access unit, and a
  two-byte AudioSpecificConfig or its equivalent absent-SBR extension. Choose S16/F32 and packed/planar PCM
  matching the configuration. The container reader can also expose HE-AAC, HE-AAC v2, multichannel AAC,
  AC-3, E-AC-3, and DTS for an external decoder. The source/container layer owns any priming and padding.
  [Compressed audio import](media-container.md#compressed-audio-import)
- Opus uses a complete packet and OpusHead with a 48 kHz output clock. The platform adapters accept family zero.
  Configure `-DHUXERUI_MEDIA_ENABLE_OPUS=ON` with target-compatible libopus
  to decode family one in supported PCM layouts. The container
  supplies pre-skip and end trim for the consumer to apply. Apple configures AudioConverter to return the complete
  packet, including a 2.5 ms first packet when pre-skip is zero. Reopen or reset when seeking into another Ogg link.
  [AudioConverter priming information](https://developer.apple.com/documentation/audiotoolbox/audioconverterprimeinfo)
- FLAC takes complete native frames and the 34-byte STREAMINFO payload. Match the sample rate and channel count
  to STREAMINFO. The shared decoder supports 5.1 with back or side surrounds and 7.1 in interleaved or planar
  S16 and F32. Use `AudioFormat::LayoutFromSpeakerMask()` with the source track's mask to preserve channel
  positions, and use the source sample clock for seeking and PCM export. Mono and stereo use the platform
  decoders listed above. MP3 takes complete MPEG Layer III frames with empty initialization data. After a seek, start at
  the demuxer's `decode_start_pts` to rebuild the MP3 bit reservoir. Linux and Web remove synthesis delay from raw MP3
  PCM and recover the trailing samples during drain. Apply the track's presentation interval to the resulting PCM.
- AVC uses avcC and its 1-, 2-, or 4-byte NAL lengths. The initial subset is progressive 8-bit 4:2:0 Baseline/Main/High,
  continuous complete input, at most 16 reference pictures. An SPS may declare frame-number gaps allowed; that flag
  alone does not imply missing pictures or make incomplete input supported. SPS dimensions and in-band SPS updates are validated against
  configured coded bounds, up to 8192×8192; platform codec limits may be lower. Initialization data is limited to 64 KiB.
  Start with a key-marked IDR and do so again after Reset. Submit one complete picture access unit in decode order.
- Video output is tightly copied CPU I420/NV12 with coded dimensions, visible rectangle, strides, pixel aspect ratio,
  and mapped color metadata. Unsupported/unreported color facts stay Unknown. Platform bottom/row padding is excluded
  where the adapter can copy the configured picture region. No implicit RGB conversion or platform surface lease exists.
- `MediaTimestamp` stores signed ticks and a positive timescale. `Rescale` uses nearest rounding, ties away from zero,
  and rejects overflow. `Compare` compares rational values without floating-point loss. Input PTS can be nonmonotonic;
  output PTS is presentation-ordered and restored to the original packet's exact rational value. Platform timestamps
  must match an accepted input after rounding to the adapter's matching timescale (100 ns on Windows, microseconds
  elsewhere). DTS and duration are optional; duration cannot be negative.
- Platform conversion can impose smaller time ranges: Web uses safe-integer microseconds; Windows uses signed 100 ns;
  GStreamer uses nanoseconds and offsets the timeline from its first decoding time to represent negative preroll.
  GStreamer packets must not precede that first decoding time. Unsupported ranges fail, never wrap or silently clamp.
- `BufferReference` retains bytes but does not freeze an application's mutable owner. Accepted input is copied before
  TrySubmit returns. Returned output owns immutable library storage, remains valid after reset/close/cleanup, and can be
  read on other threads. Copying or slicing a plane retains its output credit.

## Queue and lifecycle contract

`TryRead()` has three distinct outcomes:

| Result | Meaning |
| --- | --- |
| Failure(CodecError) | Operational failure or closed handle |
| Success(nullopt) | No output is ready now |
| Success(format / frame / EndOfStream) | One queued event; format precedes dependent frames; EOS appears once |

`TrySubmit()` returns Accepted after copying a complete packet, or WouldBlock without consuming it. Queues include
queued and adapter-retained input copies, plus output reservations for in-flight conversion. Copied-input credit is returned
when its last byte owner releases it; after platform submission the session keeps only timing and the output reservation.
Oversized packets and impossible configurations fail rather than blocking
forever. Calls copy bounded data and take short locks; they are not hard-real-time audio callbacks.

Both decoders require at least two copied-input slots. Audio requires at least four output slots and enough output bytes
for four maximum-size decoded packets. The sample bound is 1024 for AAC, the configured frame length for ALAC,
5760 for Opus, the STREAMINFO maximum block size for FLAC, and 1152 for MP3 at MPEG-1 rates or 576 at lower rates.
Android MediaCodec can buffer several packets before returning its first PCM frame.
Video conservatively requires 34 output slots and maximum-frame byte reservations: up to 16 platform delayed frames, 16 presentation-order
slots, and progress headroom. The initial implementation retains a 16-frame presentation window until Finish, even for
low-delay streams. This is a deliberate conservative bound for the decoding milestone, not a low-latency playback claim.
Defaults are 48 input/output slots, 8 MiB compressed input, and 192 MiB retained output; bytes are reserved lazily.

Retained user frames share the same output pool across Reset. They can stall conversion after a reset until released;
Reset cannot replenish their credit. Bounded adapter scratch copies and platform codec allocations are additional to the
pool counters: temporary Annex B conversion is at most four times one packet, and CPU normalization uses a bounded
frame copy. These counters are not a promise of a fixed process RSS or physical driver allocation size. No platform frame
is deliberately dropped to relieve queue pressure; unexplained missing/extra output fails the session.

| Operation | Immediate effect | Later observation |
| --- | --- | --- |
| Create | Validate and allocate a Starting session | Initialization wakes readiness or records an error |
| Finish | Seal accepted input, enter Draining | Read remaining output, then one EndOfStream; session stays open |
| Reset | Discard barrier, enter Resetting | Platform recreation completes, then wakeup; input is WouldBlock until ready |
| Close / destructor | Closed barrier, no new wakeup admission | Optional cleanup_completed reports actual platform release/quiescence |

Finish is idempotent while draining/ended. Pending resets coalesce. Close takes precedence over initialization/reset,
can run inside wakeup, and never waits for platform disposal or an admitted callback. An admitted wakeup may finish after
Close returns. A fatal error remains readable in Failed while automatically cleaning up; later Close changes it to
Closed without another completion.

Configure optional `wakeup` and `cleanup_completed` callbacks at creation. They are serialized, run outside locks,
and are never inline on API calls. Each desktop or mobile session runs codec work and wakeups on its own worker. Another
session's blocked platform call does not occupy that worker. Callbacks may run before the initiating call returns.
Capture independently owned/weak application state. Wakeups can coalesce; drain output and retry input until empty/full.
Callbacks must not throw or block on codec work. A returned CPU frame's final release only signals readiness; it does not
invoke application callbacks on the releasing thread.

Cleanup completion occurs exactly once after Close, destruction, or fatal failure. Success means library/API-level platform
resources have been released, admitted wakeups have returned, and the desktop or mobile session's worker has exited. It does not
certify physical driver/browser cache reclamation. Retained CPU output does not delay it. Release errors report Failure
after application callbacks are quiescent; unsafe stuck platform work leaves completion pending. A timeout is never
fabricated as success. On Web, retired promise/copy handlers retain only inert JS-side state and cannot call WASM or
restore an application callback.

After observing completion, allow its dispatch to return. Module unload or worker termination additionally needs the host's
fence over every session and executor. Canceling an application's observation does not cancel platform cleanup.

## Reading output

The headers contain complete method contracts. This helper illustrates the three read branches without a polling loop
on a UI thread; call it from the application's scheduled consumer when wakeup signals readiness:

```cpp
#include <huxerui/media_codec.h>

using namespace huxerui::media;

CodecResult<bool> DrainAudio(AudioDecoder& decoder,
    const std::function<void(const AudioFrame&)>& consume) {
  for (;;) {
    auto result = decoder.TryRead();
    if (!result.Succeeded()) return CodecResult<bool>::Failure(result.Error());
    if (!result.Value()) return CodecResult<bool>::Success(false);
    auto& output = *result.Value();
    if (const auto* frame = std::get_if<AudioFrame>(&output)) consume(*frame);
    else if (std::holds_alternative<EndOfStream>(output)) return CodecResult<bool>::Success(true);
  }
}
```

The consumer must arrange its own scheduling and lifetime. Do not capture a reference to a local decoder in config
callbacks and assume Create has returned; platform callbacks may race that assignment. A format event is useful for
reconfiguring a consumer, and each frame also carries its complete format. No PCM device or texture is created here.

## H.264 video encoding

`VideoEncoder` uses the same asynchronous creation, wakeup, reset barrier, retained-storage, and cleanup rules as
the decoders. It accepts CPU I420/NV12, progressive eight-bit 4:2:0 SDR pictures. Dimensions must be positive, even,
and at most 8192×8192, with a full visible rectangle, square pixels, and no rotation. Each input frame must match the
configured format; row/pixel strides may vary. The library copies active samples before returning `Accepted`.
The encoder takes the supplied CPU pixel values and format as-is. For container output, pass its configuration
and access units to [`MediaMuxer`](media-container.md).

Choose `H264Profile::Baseline`, `Main`, or `High`; the default is High. Profile and `max_b_frames` are independent:

| B-picture value | Contract |
| --- | --- |
| `0` (default) | Forbid B pictures; unsupported controls fail rather than enabling them |
| Positive, at most 16 | Bound consecutive B pictures without requiring any; Baseline rejects this configuration |
| `std::nullopt` | Let the platform choose within the bounded processing window; Baseline still produces no B pictures |

The expected frame rate is a positive rational at most 240 fps and guides compression/rate control. PTS and supplied
positive duration remain authoritative, including variable frame intervals. PTS must increase strictly both as exact
rational time and after microsecond rounding. Use a new session to change geometry, profile, bitrate, or color metadata.
`bitrate` sets the target average in bits per second. The encoder may adjust the target. On Linux, the library
converts the target to the nearest whole kbit/s within the GStreamer encoder's property range.
Use `bitrate_mode` to request variable or constant rate control. `Automatic` keeps the backend default.
An optional `peak_bitrate` must be at least the target, fit a signed 32-bit integer and use automatic or
variable mode. The peak applies over a rate-control window. Individual packets can vary in size even
with constant rate control. Use `max_packet_bytes` for the separate packet allocation limit.

Both video configurations accept `acceleration` with `Automatic`, `PreferHardware`, or `PreferSoftware`.
Encoder `realtime` is a latency hint. Storage, layout, and mandatory codec requirements take priority.
Explicit rate controls that the adapter cannot provide return `Unsupported`. Always check the full
configuration and handle output errors.

| Adapter | AVC and HEVC rate controls | Selection and latency |
| --- | --- | --- |
| macOS and iOS | Average rate, optional one-second data rate limit, or constant rate where VideoToolbox accepts it | VideoToolbox hardware preference where available and a real-time hint. ProRes 4444 retains software encoding for alpha. |
| Android | MediaCodec VBR or CBR, without a portable peak limit | System selection by default. A software preference tries the system C2 AVC/HEVC codec first. Real-time priority is optional. |
| Windows | Media Foundation CBR, unconstrained VBR or peak-constrained VBR when the transform accepts them | CPU or D3D11 storage determines the transform path. Real-time control depends on the transform. |
| Linux | GStreamer average bitrate only | Decoder factory preference among compatible elements. The CPU AVC encoder can select a faster preset. |
| Web | WebCodecs variable or constant rate where accepted, without a peak limit | Hardware preference and quality or real-time latency mode. A dropped picture fails the encode. |

The optional libaom encoder runs on CPU with VBR or CBR and optional real-time usage. ProRes uses
profile-defined compression. Neither accepts a peak bitrate.

`key_frame_interval` is a target distance in pictures. `RequestKeyFrame()` coalesces requests for a future IDR; it does
not identify a specific input picture. Packet `key_frame` is derived from actual IDR syntax.

Output is `VideoEncodeFormat`, then complete `EncodedPacket` access units in decode order, then one `EndOfStream`.
An empty stream can end without a format event. Each NAL uses a four-byte big-endian length; SPS/PPS are in `avcC`.
Repeated SPS/PPS and access-unit delimiters are removed after validation. Optional AVC base-layer extension prefixes
are validated and removed; extension-layer pictures are unsupported. `VideoEncodeFormat` reports actual coded bounds
and the visible rectangle. For example, 1080 visible rows may need 1088 coded rows; use the reported coded dimensions
and initialization data for `VideoDecoderConfig`.

With B pictures, packet PTS can move backward. The session matches each output to its accepted picture and restores
the original rational PTS and duration, rather than attaching timing in FIFO order. DTS is optional and only uses
reliable platform timing. Android/Web leave it absent. Windows uses a bounded fixed codec clock to identify reordered
pictures and omits DTS once variable input timing makes that clock unsuitable for the input timeline. Do not derive
DTS from PTS or assume absent DTS means presentation order. A muxer must handle that limitation explicitly.

The reordered MP4 export uses the source track's clock when available and falls back to 9 MHz. It preserves source
PTS and converts the first reported DTS to the output clock. The same converted frame duration is written to MP4
and used to advance DTS, preserving the final displayed picture's interval to the output clock's precision even
when another picture follows it in decode order. Export requires DTS in this mode. The Baseline path explicitly
disables reordering.

The default video limits are four copied inputs/64 MiB and eight compressed outputs/32 MiB, with 4 MiB maximum per
packet. Input must fit one packed picture. Output must fit at least two full maximum-packet reservations, or
`max_b_frames + 2` for a positive bound. Adapter controls use a progress window of at most 32 pictures and may require
more headroom. Reserve before platform submission, then reduce the byte charge to the actual payload. A one-byte
slice still holds the entire originating packet credit. Reset does not replenish held credit, and oversized output
fails with `ResourceExhausted`. Platform codec allocations and bounded conversion scratch are additional.

### Video encoder platform limits

| Platform | Backend and controls | Validation |
| --- | --- | --- |
| Windows | System synchronous H.264 MFT; Baseline/Main/High, numeric B bounds 0..2 and Auto | Native round trips, real B reordering, requested IDR, variable PTS, crop, padded input and cleanup on Windows 11 |
| Linux | GStreamer `x264enc` + `h264parse`; Baseline/Main/High, numeric B bounds 0..16 and Auto | Headless native round trips and shared contracts on Ubuntu 24.04/WSL; no GTK initialization |
| Android | NDK MediaCodec API 28+; Main/High numeric B bounds require API 29+, with codec confirmation for positive bounds; interpretable packed I420/NV12 CPU input or Surface input | Baseline, Main, and High MP4 readback from CPU and Surface input on Android 12 (TAS-AN00), including Surface recording with 4 Mbps negotiated to 4.8 Mbps |
| iOS | Independent VideoToolbox implementation; zero or Auto B pictures; positive numeric bounds return `Unsupported` | Simulator Baseline/Main/High round trips and High profile automatic B pictures with variable-frame-rate MP4 readback |
| macOS | Independent VideoToolbox implementation with the same B-policy limitation | Native H.264 round trips and two-slot output regression on Apple Silicon |
| Web | WebCodecs quality mode by default. Baseline with zero/Auto, Main/High with Auto only | Chrome C++/WASM Baseline/Main/High round trips and Node bridge contracts |

The library minimum on Android remains API 23; video encoding resolves newer NDK entry points at runtime and
returns `Unsupported` below API 28. Android pairs the requested AVC or HEVC profile with a level that fits the coded
dimensions, frame rate, and target bitrate. It starts at the lowest eligible level and uses MediaCodec format
support when available, then confirms the configuration on the encoder. MediaCodec receives the B-picture bound
separately and may use fewer B pictures. The output configuration carries the level emitted by MediaCodec.
Linux requires installed x264/parser plugins and does not install them for the
application. Apple `MaxFrameDelayCount` bounds retained work; it is not treated as a numeric B-picture bound.
WebCodecs has no portable exact B control, so Main/High with the default zero policy returns `Unsupported`.
Web defaults to quality mode. Real-time mode permits dropped pictures, which the library reports as an error. A nonterminal flush makes progress within
the reserved window without discarding accepted input. Probe success does not guarantee later output negotiation.

### HEVC

Set `VideoEncoderConfig::codec = CodecId::Hevc` and choose the input layout. I420 and NV12 request Main.
P010 requests Main10. Both take even SDR 4:2:0 pictures with the same geometry and queue contracts as H.264.
The session emits `VideoEncodeFormat::codec = CodecId::Hevc`, an `hvcC` record with complete VPS/SPS/PPS,
and four-byte-length access units. Repeated parameter sets and delimiters are checked and removed so the
packets can be muxed with the `hvc1` sample entry. The first encoded picture must be IDR, and packet key flags
identify actual IDR pictures. When configuring a decoder or muxer, use the codec, initialization record, and
coded/visible geometry from the format event.

Use `QueryCapabilities(CodecId::Hevc, completion)` for candidates and `Probe()` for the full configuration.
Android and Web account for the longest dimension, luma sample rate, and the bitrates of Main and High tiers.
The encoder checks requested SDR range, primaries, transfer, and matrix against the HEVC sequence header.
The available component, CPU pixel layout, bit depth, and B-picture policy can vary independently.
When a backend omits DTS, export can use PTS as decode time only when decode order is known to match presentation order.
The example uses automatic B-picture selection for HEVC on Web and the iOS Simulator. On Web, it checks that
packet PTS strictly increase before using them as DTS. On the iOS Simulator, it uses the encoder's DTS.
The simulator HEVC adapter waits for its reserved encoding window to fill before forcing nonterminal output
when VideoToolbox rejects `MaxFrameDelayCount`. End of stream drains any remaining pictures.

| Platform | HEVC backend | Validation |
| --- | --- | --- |
| Android | NDK MediaCodec, CPU byte buffers. P010 requires API 33+ and a codec exposing that layout. Encoding requires API 28+. | Main encode, `hvc1` MP4 readback, and decode on Android 12 hardware. The system software encoder was used. |
| iOS | Independent VideoToolbox adapter. Physical device availability is configuration dependent. The simulator requires automatic B-picture selection. | Simulator Main and Main10 `hvc1` MP4 round trips with reordered PTS and variable frame durations. Main preview export checks every picture's presentation interval. |
| macOS | Independent VideoToolbox adapter. Zero or automatic B pictures. | Main and Main10 encode, `hvc1` MP4 readback, and decode on Apple Silicon. |
| Windows | Synchronous Media Foundation CPU transforms and D3D11 hardware encoding for SDR Main. Main10 depends on the CPU transform accepting P010. Decoder output retains signaled BT.2020 primaries and matrix, PQ or HLG transfer, and nominal range. | Intel hardware encoded 20 SDK texture pictures to MP4, and Linux independently decoded and verified the watermarks. Windows CPU round trips and GPU transcode require a suitable installed HEVC decoder and remain pending. |
| Linux | GStreamer `h265parse` with an installed decoder and `x265enc` for encoding. CPU P010 uses GStreamer conversion. | Main and Main10 CPU round trips and preview export passed under Ubuntu 24.04/WSL with GStreamer 1.24.2. The Main10 preview and export retain the rotated MOV's presentation geometry. |
| Web | WebCodecs with automatic B-picture selection. Main10 decode requires CPU `I420P10` frames. Main10 encode requires the browser to accept the profile and ten-bit input. | Main C++/WASM encode/decode and preview export passed in Chrome. The test browser rejected Main10 encoding and decoded Main10 without exposing CPU YUV planes. |

### GPU video

For SDR H.264 and HEVC Main, select `VideoStorage::Platform` in the decoder and encoder configurations and probe the
chosen codec. Read the storage kind through `VideoFrame::Storage()`. Web uses `VideoPixelFormat::Opaque` and retains
the browser image through preview publication and encoding.
Use `MakeVideoFrame()` to retain a published SDK texture image for `VideoEncoder::TrySubmit()`. The frame carries
explicit PTS and remains fixed across newer publications and queue retries.
See [GPU video](gpu-video.md) for single-frame SDK textures, preview publication, and the validation matrix.

### Bounded encoding pump

Configure a session from a supported `VideoFormat` and use a pending frame index or one pending source frame:

```cpp
VideoEncoderConfig config;
config.input = format;
config.profile = H264Profile::High;
config.max_b_frames = std::nullopt;
auto created = VideoEncoder::Create(config);
if (!created.Succeeded()) return;
auto encoder = std::move(created).Value();
```

This scheduled pump drains outputs while retrying input. `pictures` and all referenced session state must remain
alive between calls. The consumer handles configuration and stores or forwards packets within its own capacity;
it must not retain every packet against the encoder pool while waiting for EOS.

```cpp
CodecResult<bool> PumpVideo(VideoEncoder& encoder, std::span<const VideoFrame> pictures,
    std::size_t& next, bool& finishing, const std::function<void(VideoEncodeOutput)>& consume) {
  for (;;) {
    auto read = encoder.TryRead();
    if (!read.Succeeded()) return CodecResult<bool>::Failure(read.Error());
    if (read.Value()) {
      const bool ended = std::holds_alternative<EndOfStream>(*read.Value());
      consume(std::move(*read.Value()));
      if (ended) return CodecResult<bool>::Success(true);
      continue;
    }
    if (next < pictures.size()) {
      auto submitted = encoder.TrySubmit(pictures[next]);
      if (!submitted.Succeeded()) return CodecResult<bool>::Failure(submitted.Error());
      if (submitted.Value() == SubmitStatus::WouldBlock) return CodecResult<bool>::Success(false);
      ++next;
    } else {
      if (!finishing) {
        auto finish = encoder.Finish();
        if (!finish.Succeeded()) {
          if (finish.Error().code == CodecErrorCode::InvalidState) return CodecResult<bool>::Success(false);
          return CodecResult<bool>::Failure(finish.Error());
        }
        finishing = true;
      }
      return CodecResult<bool>::Success(false);
    }
  }
}
```

Initialize `next = 0` and `finishing = false`. Call from scheduled work after readiness, output, or capacity wakeups;
do not busy-wait on the UI/event-loop thread. `true` means EOS was consumed and the pump should stop. `Finish()` seals
input; keep draining until EOS. `Reset()` can discard a running/draining stream immediately, and `Close()` starts
asynchronous cleanup. Use owned/weak callback captures and observe `cleanup_completed` when resource release matters.
The Frames preview's [streaming round trip](../examples/preview/src/decoded_clip.cpp) uses bounded queues. It
submits individual pictures in the Baseline path and groups up to four in the reordered path.

## Validation

With `HUXERUI_MEDIA_BUILD_TESTS=ON`, CTest adds `media_codec_contract` and, on enabled desktop and mobile codec platforms,
`media_codec_native`. Node adds `media_codec_web_contract`. The native executable is a non-UI installed-SDK consumer:

```sh
build/tests/tests/media_codec_native_tests tests/fixtures/codec
```

The generated fixtures and provenance are in [tests/fixtures/codec](../tests/fixtures/codec/README.md). Tests cover exact
time conversion/overflow, invalid plane ranges, input snapshots, retained output budgets across reset, logical barriers,
close during initialization/from wakeup, pending/failed cleanup, actual AAC sample/frame counts, B-frame presentation
order, format events, EOS, repeated reset, move/destructor retirement, and CPU data retained through cleanup. Regression
cases exercise allocation failures, matching 100 ns PTS, session worker isolation and exit, tight Apple AAC input
credit, legacy Android output metadata, and appsrc backpressure when GStreamer tests are enabled.

On Windows and Linux, `media_codec_native_mp3`, `media_codec_native_flac`, and `media_codec_native_opus` demux
complete audio fixtures and compare decoded packet counts, exact PTS, and PCM sample totals across a reset and second
drain. The cases report a skip when the configuration is unsupported by the installed media components.

The [audio encoder tests](../tests/audio_encoder_native.cpp) check ALAC short and complete blocks,
multichannel speaker order, Vorbis overlap timing, Opus pre-skip, final trim, and container readback.
Pass an empty output directory to `media_audio_encoder_native_tests` to keep encoded files and source
PCM for independent checks. Enable each optional backend when configuring its tests.

The VP8 and VP9 native cases run `media_codec_native_tests --video <fixture>` and check frame counts, exact PTS,
drain, reset, and retained output. For device runs, stage the files from `tests/fixtures/container` and run
`media_container_preview_tests --vpx <fixture-directory>` for preview, repeated seeks, and WebM/MKV copy.
Build with `HUXERUI_MEDIA_BUILD_TESTS=ON` and the SDK's testing component.

For the browser bridge, serve the repository over localhost and open
[tests/codec_web_native.html](../tests/codec_web_native.html). It decodes the same AAC/AVC fixtures through WebCodecs,
checks CPU copies/counts/EOS, and releases the codecs. With Web tests enabled, build `media_codec_web_native` and serve
its generated `tests/codec_wasm.html` beside the JS/WASM/data files. That test invokes the C++ AudioDecoder and
VideoDecoder APIs, decodes both fixtures, resets both sessions, and observes cleanup while retaining CPU output.
Open `tests/codec_wasm.html?storage=platform` to disable browser pixel reads and verify the SDK texture after reset
and cleanup. Open `tests/codec_wasm.html?backpressure=1` to stall the WebCodecs queue and check reference packets against
both input limits, then resume and drain. The separate Node test checks platform frame ownership and injects late support, flush, and copy
completions after retirement. Controlled worker shutdown
still needs dedicated validation. Physical iOS devices, Linux hardware/plugin diversity, stress/RSS, and release-failure injection
in platform APIs remain validation work; shared fake-backend failure tests do not replace those checks.

On macOS, Windows, and Linux with `HuxerUI::testing` available, `media_container_preview` verifies repeated seeks,
PCM across a zero-pre-skip Ogg link, WAV sample counts, and movie export and readback. Windows and Linux check that the
MP3 waveform begins at the start of the trimmed WAV. The Linux run also verifies Main and rotated Main10 preview export.
The Matroska HEVC case verifies packet copy and repeated preview seeks where the decoder is available.
The macOS MP4 cases cover `avc3` with a PPS change, `hev1` with repeated parameter sets, deferred
initialization, and preview after seeking. The open-GOP fixture verifies continuous presentation and
entry at two CRA pictures. Native encoder tests exercise accepted VBR, peak and CBR controls, explicit
HEVC BT.709 color and all six macOS ProRes sample entries.
For Web, build `media_container_preview_tests` and serve the generated `tests/container_preview_wasm.html` with its
JS/WASM/data files. Click **Run preview checks** to authorize browser audio. The test exercises VP8 and VP9 with Opus,
repeated seeks, WebM/MKV packet copy, and audio packet copy with a yielding application callback. Regular and fragmented
AAC retain their packets and timing. The Web M4A has its index after the media data. The Web and iOS Simulator runs also
encode the Main HEVC fixture and compare the exported picture timestamps.

A local Apple Silicon Release archive comparison against the pre-codec commit grew from approximately 0.54 MiB to
1.04 MiB (about 0.50 MiB). These figures exclude system frameworks and vary by toolchain. The existing macOS preview,
which does not call a codec API, contains no decoder/session/platform codec entry-point symbols. Web includes the small
codec JS bridge as a pre-JS resource even when C++ codec objects are not linked. Address/undefined-behavior sanitizer
runs of the shared contract and macOS native decoder tests passed; this is not a process-RSS or driver-memory benchmark.

H.264 encoding adds `media_video_encoder_contract`, `media_video_encoder_native`, and, when Node is available,
`media_video_encoder_web_contract`. The native test generates padded I420/NV12 input and checks Baseline/Main/High,
real B pictures on Windows/Linux, exact PTS/duration through reordering, variable intervals, non-macroblock crop,
requested IDR, short/empty drain, retained packets, and a decoder round trip with luma error tolerance. Shared tests
inject bad output identity, oversized packets, backpressure, retained slices across reset, blocked startup, close from
wakeup, and independent cleanup errors. Run the encoding subset with:

```sh
ctest --test-dir build/tests -R media_video_encoder --output-on-failure
```

For Web, build `media_video_encoder_web_native` and serve its generated `tests/video_encoder_wasm.html` beside
the JS/WASM files over localhost. The C++ test exercises all available requested profiles and decoder round trips.
Node tests separately cover bounded progress flushes, late callbacks/promises, unsupported controls and malformed
output. On Android, run the AVC profile regression with `media_video_gpu_tests` and the H.264 preview fixture on the
device. Each run checks the output profile, picture count, and timing by reopening the MP4.

```sh
for input in cpu gpu; do
  for profile in baseline main high; do
    ./media_video_gpu_tests preview-avc-aac.mp4 - "$input" 1280 720 4000000 "$profile" || exit 1
  done
done
```

The TAS-AN00 run produced Level 3.1 for all six 720p configurations and Level 4 for a 1080p High Surface run.

Capability discovery adds `media_codec_capabilities`, `media_codec_capabilities_contract` on native targets, and
`media_codec_capabilities_web_contract` when Node is available. The public API test queries all four codecs without
Runtime or Install. Shared tests cover unknown versus unavailable evidence, independent workers, capture cleanup,
post-TLS completion, discovery failures, and a rejected audio reference followed by support at another rate.
Node checks bounded reference queries, unchanged configuration evidence,
and promise retirement. Run the subset with `ctest --test-dir <build> -R media_codec_capabilities --output-on-failure`.
For a browser, build `media_codec_capabilities_tests` and serve the generated `tests/codec_capabilities_wasm.html`.
Windows/Linux and macOS native queries and Android/Web compilation are validated. iOS device
validation remains pending; prior codec-session validation does not validate the new discovery adapter.
