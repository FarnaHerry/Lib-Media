#pragma once

/// @file
/// @brief Headless, bounded, asynchronous audio and video encoding and decoding.
///
/// Include <huxerui/media_codec.h> and link HuxerUI::Media. Use these sessions directly from headless code.
/// Decoders accept initialization data and complete compressed access units in decode order, then emit format
/// events and retained frames. The audio encoder accepts contiguous PCM and emits stream configuration, retained raw
/// access units, and sample accounting. The video encoder accepts CPU YUV frames or supported platform images.
/// It emits codec configuration and retained access units in decode order. A successful drain ends with one EndOfStream event.
/// Platform video frames can be published as HuxerUI textures.

#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <huxerui/media_format.h>
#include <huxerui/paint.h>

namespace huxerui {
class ExternalTexture;
}

namespace huxerui::media {
namespace detail {
template<class Output> class DecoderState;
struct VideoDecoderAccess;
class AudioEncoderState;
class VideoEncoderState;
}

/// @brief Portable categories for configuration, encoding, decoding, and cleanup errors.
///
/// A full input queue reports the successful status SubmitStatus::WouldBlock.
enum class CodecErrorCode {
  /// The codec, profile, CPU layout, or platform capability is unavailable.
  Unsupported,
  /// A configuration, queue limit, or declared stream bound is invalid.
  InvalidArgument,
  /// The operation is not permitted in the current lifecycle phase.
  InvalidState,
  /// An access unit, PCM frame, timestamp, or platform codec value violates the configured contract.
  InvalidData,
  /// A bounded allocation or platform resource request could not be satisfied.
  ResourceExhausted,
  /// The platform API failed without a more specific portable category.
  PlatformFailure,
  /// The session has been logically retired, or the handle has been moved from.
  Closed
};

/// @brief A codec failure with a portable category and optional platform diagnostic information.
struct CodecError {
  /// Stable category for application error handling.
  CodecErrorCode code = CodecErrorCode::PlatformFailure;
  /// Human-readable diagnostic text. Use code for application decisions.
  std::string message;
  /// Platform error number or subsystem identifier when available. An empty string means unavailable.
  std::string platform_code;
};

/// @brief SDK result carrying an owned success value or a CodecError.
///
/// Check Succeeded() before accessing Value() or Error(). Accessing the unavailable branch throws std::logic_error.
/// References from those accessors borrow the result. Copy or move the stored value to keep it independently.
/// @tparam T Success type. Use void for operations that confirm acceptance or completion without a payload.
template<class T> using CodecResult = Result<T, CodecError>;

/// @brief Limits on retained input and output reservations for one session.
///
/// Input capacity counts compressed packets for decoding and PCM or video frames for encoding, including storage still
/// retained by an adapter. It becomes available when the last owner releases the storage. Output capacity is
/// reserved before platform conversion and covers in-flight, reordered, queued, and consumer-held frames or packets.
/// Retaining a plane, slice, or platform frame keeps the entire originating output reservation across Reset().
/// Release retained output to let pending input advance when the output pool is full.
///
/// Decoders require at least two input slots and a positive input byte limit. Audio decoding requires four output
/// slots sized for the largest access unit of the configured codec. Video requires 34 output slots sized for the coded bounds.
/// Charge each video slot by its coded layout. I420 and NV12 use one byte per luma sample and two bytes per
/// chroma position. P010 and P210 double the component width, and P210 has a chroma row for every luma row.
/// Opaque reserves four bytes per coded pixel.
/// Both output limits must accommodate the required slots. Platform codec and adapter scratch allocations are separate.
/// AudioEncoderConfig and VideoEncoderConfig specify their respective input and compressed output minimums.
/// @see AudioDecoderConfig::limits, VideoDecoderConfig::limits, AudioEncoderConfig::limits, VideoEncoderConfig::limits
struct QueueLimits {
  /// Maximum number of input packets or uncompressed frames still retained. Defaults to 48.
  std::size_t input_items = 48;
  /// Maximum total retained input bytes. A larger single packet or frame is rejected. Defaults to 8 MiB.
  std::size_t input_bytes = 8 * 1024 * 1024;
  /// Maximum number of output frame or packet reservations. Defaults to 48, subject to output_bytes.
  std::size_t output_items = 48;
  /// Maximum total bytes reserved for output. Decoders charge the maximum configured frame size per slot.
  /// Audio encoding reserves 64 KiB per pending packet, then reduces the charge to its actual payload size.
  /// Video encoding reserves VideoEncoderConfig::max_packet_bytes per picture and reduces it after encoding.
  /// The default is 192 MiB; individual configurations can supply smaller defaults. Storage is allocated as needed.
  std::size_t output_bytes = 192 * 1024 * 1024;
};

/// @brief Configuration for decoding complete compressed audio access units to CPU PCM.
///
/// The decoder preserves the stream's layout and sample rate. FLAC, Vorbis, and Opus with mapping family one
/// support ordered 5.1 and 7.1 PCM where the selected backend supports the configuration. Opus uses a 48 kHz clock.
/// Choose PCM packing and sample representation in output. Apply container trim and seek preroll to the
/// decoded timeline. Use Probe() to check the selected codec and stream configuration on the current platform.
/// @see AudioDecoder::Create(), AudioDecoder::Probe()
struct AudioDecoderConfig {
  /// Two-byte AudioSpecificConfig for AAC-LC, 24-byte ALACSpecificConfig for ALAC, OpusHead for Opus,
  /// the 34-byte STREAMINFO payload for FLAC, or the Xiph-laced Matroska `A_VORBIS` headers for Vorbis.
  /// AAC-LC configurations with the standard absent-SBR sync extension are also accepted.
  /// Leave empty for MPEG Layer III, whose complete frames carry their own configuration.
  Bytes initialization_data;
  /// Requested PCM format. Set the sample rate and channel layout to match the compressed stream.
  /// For multichannel audio, use the demuxed track's speaker mask to choose the layout.
  /// S16 and F32 are available with either interleaved or planar packing, subject to backend support.
  AudioFormat output;
  /// Retained input and output bounds. See QueueLimits for the audio minimum and byte accounting.
  QueueLimits limits;
  /// Optional coalesced signal for readiness, output, returned queue capacity, or an asynchronous error.
  /// Schedule application work to drain TryRead() and retry pending input until no further progress is possible.
  /// This callback may call Close(). It must return promptly without throwing or waiting for decoder work.
  /// Use owned or weak captures that remain safe if initialization runs before Create() returns.
  std::function<void()> wakeup;
  /// Optional final callback delivered once when teardown completes after Close(), destruction, or fatal failure.
  /// It follows all admitted wakeups and, on desktop and mobile platforms, the exit of the session's worker.
  /// Success confirms platform resources have been released or safely detached at the codec API boundary.
  /// The driver or browser can reclaim its own storage later. Failure reports a cleanup error independently of
  /// any decoding error. Platform work that cannot safely be retired leaves it pending.
  /// Retained CPU frames remain readable and do not delay completion. The callback must return promptly and not throw.
  std::function<void(CodecResult<void>)> cleanup_completed;
  /// Coding of the configuration and access units. Use Aac, Alac, Opus, Flac, Mp3, or Vorbis.
  /// A fresh or reset Vorbis decoder consumes one packet to prime synthesis before producing PCM.
  /// ALAC accepts mono, stereo, or Surround51Back on Apple platforms and with the optional software codec.
  /// Probe() checks the concrete configuration.
  CodecId codec = CodecId::Aac;
};

/// @brief Preferred video implementation. The adapter can fall back when the preference is unavailable.
enum class VideoAcceleration {
  Automatic,      ///< Let the platform choose a compatible implementation.
  PreferHardware, ///< Favor a hardware codec when the adapter can select one.
  PreferSoftware  ///< Favor a software codec when the adapter can select one.
};

/// @brief Rate-control request for compressed video. Probe the complete configuration before encoding.
enum class VideoBitrateMode {
  Automatic, ///< Use the backend's default target-rate policy.
  Variable,  ///< Allow the encoder to distribute bits according to picture complexity.
  Constant   ///< Request constant bitrate control. Individual packet sizes can still vary.
};

/// @brief Configuration for decoding video packets to retained frames.
///
/// AVC supports Baseline, Main, and High profiles with at most 16 reference pictures and continuous frame
/// numbering. HEVC supports single-layer Main and Main10 4:2:0. VP8 and VP9 profile 0 produce eight-bit 4:2:0.
/// AV1 supports single-spatial-layer Main, eight- or ten-bit SDR 4:2:0, with CPU output. On macOS, progressive ProRes 422
/// Proxy, LT, 422, and HQ decode to CPU 4:2:0 or to P210 for ten-bit 4:2:2. ProRes 4444 and 4444 XQ can
/// also return packed Ayuv16 with full-range alpha. On iOS, supported ProRes 422 configurations decode to CPU 4:2:0.
/// Probe the concrete configuration for platform support, storage, and pixel layout. A fresh or reset session
/// requires a marked random-access packet, such as an AVC IDR, HEVC IDR/CRA/BLA, or independent ProRes frame.
/// @see VideoDecoder::Create(), VideoDecoder::Probe()
struct VideoDecoderConfig {
  /// Decoder configuration of at most 64 KiB. Supply avcC for AVC or hvcC for HEVC.
  /// Missing parameter sets must be supplied by the first marked random-access packet. In that case
  /// Create() defers platform initialization and Probe() needs a complete configuration to test support.
  /// AVC and HEVC pictures use the configuration's NAL length field size of 1, 2, or 4 bytes.
  /// VP8 leaves this empty. VP9 profile 0 accepts an empty configuration or Matroska/WebM codec feature metadata.
  /// For AV1, supply the AV1CodecConfigurationRecord from av1C or Matroska/WebM CodecPrivate.
  /// Leave empty for ProRes. Each packet carries its own frame header.
  Bytes initialization_data;
  /// Maximum coded luma width in pixels, in [1, 8192]. The backend can impose smaller limits.
  /// Together with height, configures the codec and sizes output reservations. Use a new session for larger bounds.
  /// For ProRes, provide the exact coded width and height.
  std::uint32_t width = 0;
  /// Maximum coded luma height in pixels, in [1, 8192], subject to the platform limit described for width.
  std::uint32_t height = 0;
  /// Requested pixel layout. Use I420 or NV12 for eight-bit CPU output and P010 for ten-bit 4:2:0 CPU output.
  /// AV1 uses NV12 or I420 for Main 8 and P010 for Main 10. macOS ProRes supports P210 for 4:2:2 and Ayuv16 for 4:4:4:4.
  /// SDR output with platform storage uses NV12 on macOS, iOS, and Windows, and Opaque on Android and Web.
  VideoPixelFormat output = VideoPixelFormat::NV12;
  /// Retained input and output bounds. See QueueLimits for the video minimum and byte accounting.
  QueueLimits limits;
  /// Optional readiness callback with the delivery, capture, and execution contract of AudioDecoderConfig::wakeup.
  std::function<void()> wakeup;
  /// Optional teardown callback with the resource and lifetime contract of AudioDecoderConfig::cleanup_completed.
  /// Returned platform frames may retain their retired image pool independently of this callback.
  std::function<void(CodecResult<void>)> cleanup_completed;
  /// Coding of the supplied configuration and packets. Supports H264, Hevc, Vp8, Vp9, Av1, and ProRes.
  /// QueryCapabilities(codec, ...) lists candidates. Probe() tests a concrete configuration.
  CodecId codec = CodecId::H264;
  /// Selects the returned frame storage. Platform storage requires a compatible codec on macOS, iOS, Android,
  /// Windows, or Web. On Web, create, use, and release a platform decoder and its frames on the browser main thread.
  VideoStorage output_storage = VideoStorage::Cpu;
  /// MOV sample entry from the ProRes track's description. An empty entry selects standard 422 (apcn).
  std::string prores_sample_entry;
  /// Implementation preference. Pixel layout, storage, and stream support take precedence.
  VideoAcceleration acceleration = VideoAcceleration::Automatic;
};

/// @brief H.264 profiles described by the video codec APIs.
enum class H264Profile {
  /// Baseline or Constrained Baseline, without B pictures.
  Baseline,
  /// Main profile with optional B pictures.
  Main,
  /// Eight-bit 4:2:0 High profile with optional B pictures.
  High
};

/// @brief Knowledge about an individual codec capability at query time.
///
/// Supported means the option is admitted by the adapter or advertised by a matching platform component for
/// at least one configuration. It does not imply that independently listed options can be combined arbitrarily.
/// Unknown must not be treated as Unsupported. Probe the complete configuration before creating a session.
enum class CodecSupport {
  /// The platform did not expose enough information to decide.
  Unknown,
  /// The library rejects the option or a required platform facility is definitely unavailable.
  Unsupported,
  /// The option is admitted or advertised, subject to configuration and resource checks.
  Supported
};

/// @brief One library-supported candidate value and the knowledge available about its platform support.
/// @tparam T Audio/video representation, sample rate, channel layout, or H.264 profile value.
template<class T> struct CodecCapability {
  /// Candidate value. Query results include the library's candidates even when platform information is unknown.
  T value{};
  /// Individual support information; it is not a promise about combinations with other candidates.
  CodecSupport support = CodecSupport::Unknown;
};

/// @brief Inclusive unsigned bounds and a reported increment for a codec property.
///
/// Values are bounding information rather than a complete list of valid configurations. A valid value is within
/// [minimum, maximum] and follows minimum + n * step, but other codec constraints can still reject it.
struct CodecUIntRange {
  /// Smallest reported value.
  std::uint32_t minimum = 0;
  /// Largest reported value, at least minimum.
  std::uint32_t maximum = 0;
  /// Positive reported increment. One means no narrower increment is known.
  std::uint32_t step = 1;
};

/// @brief Audio property bounds reported by library validation or a platform component.
///
/// An empty field means unknown or unreported. In particular, zero is never substituted for an unknown maximum.
/// Sample-rate bounds do not replace the discrete sample_rates candidates or the AAC initialization contract.
struct CodecAudioLimits {
  /// Sample-rate bounds in samples per second per channel, when known.
  std::optional<CodecUIntRange> sample_rate;
  /// Channel-count bounds, when known. See the candidate layouts for supported channel configurations.
  std::optional<CodecUIntRange> channels;
  /// Average bitrate bounds in bits per second, when known.
  std::optional<CodecUIntRange> bitrate;
};

/// @brief Video property bounds reported by library validation or a platform component.
///
/// Bounds can depend on profile, dimensions, frame rate, and other settings. They do not describe a Cartesian
/// product of supported configurations. An empty field is unknown; use Probe() to validate a selected combination.
struct CodecVideoLimits {
  /// Coded luma width bounds, when known.
  std::optional<CodecUIntRange> width;
  /// Coded luma height bounds, when known.
  std::optional<CodecUIntRange> height;
  /// Required width multiple, independently of the reported width interval, when known.
  std::optional<std::uint32_t> width_alignment;
  /// Required height multiple, independently of the reported height interval, when known.
  std::optional<std::uint32_t> height_alignment;
  /// Maximum reported frames per second, when known; positive input frame rates remain required for encoding.
  std::optional<double> maximum_frame_rate;
  /// Average bitrate bounds in bits per second, when known.
  std::optional<CodecUIntRange> bitrate;
};

/// @brief Discovery snapshot for an audio codec on the current adapter.
///
/// Availability describes discovery of a suitable component, not successful decoding or a resource reservation.
/// Library limits and platform limits are separate: an absent platform bound must not be replaced by a library
/// maximum and presented as a device limit. These snapshots own their values and can be retained independently.
/// @see AudioDecoder::QueryCapabilities(), AudioDecoder::Probe(), CodecSupport
struct AudioDecoderCapabilities {
  /// Whether the adapter discovered a suitable component. Unknown allows a later concrete Probe().
  CodecSupport availability = CodecSupport::Unknown;
  /// Whether the current adapter can use hardware acceleration for some configuration, when reliably known.
  /// This does not identify the implementation selected by a later Create().
  CodecSupport hardware_acceleration = CodecSupport::Unknown;
  /// Optional diagnostic explaining unavailable or incomplete discovery; not a stable machine-readable code.
  std::string diagnostic;
  /// Candidate PCM sample representations at the library output boundary.
  std::vector<CodecCapability<AudioSampleFormat>> sample_formats;
  /// Candidate PCM packing modes at the library output boundary.
  std::vector<CodecCapability<AudioPacking>> packings;
  /// Candidate channel layouts; decoding preserves the stream's channel layout.
  std::vector<CodecCapability<AudioChannelLayout>> channel_layouts;
  /// Candidate PCM sample rates; Opus uses 48 kHz.
  std::vector<CodecCapability<std::uint32_t>> sample_rates;
  /// Fixed bounds imposed by this library.
  CodecAudioLimits library_limits;
  /// Bounds actually reported by the platform for matching components, where available.
  CodecAudioLimits platform_limits;
};

/// @brief Audio encoder discovery snapshot. The default query describes AAC-LC.
///
/// Support has the evidence and combination semantics of AudioDecoderCapabilities. Query success can report
/// Unsupported availability; a failed result instead means the discovery operation itself failed.
/// @see AudioEncoder::QueryCapabilities(), AudioEncoder::Probe(), CodecSupport
struct AudioEncoderCapabilities {
  /// Discovery of a suitable encoder component.
  CodecSupport availability = CodecSupport::Unknown;
  /// Hardware acceleration availability, when reliably known; not a later session's implementation identity.
  CodecSupport hardware_acceleration = CodecSupport::Unknown;
  /// Optional diagnostic about unavailable or incomplete discovery.
  std::string diagnostic;
  /// Candidate input sample representations.
  std::vector<CodecCapability<AudioSampleFormat>> sample_formats;
  /// Candidate input packing modes.
  std::vector<CodecCapability<AudioPacking>> packings;
  /// Candidate input channel layouts.
  std::vector<CodecCapability<AudioChannelLayout>> channel_layouts;
  /// Candidate input sample rates.
  std::vector<CodecCapability<std::uint32_t>> sample_rates;
  /// Fixed bounds imposed by this library.
  CodecAudioLimits library_limits;
  /// Bounds actually reported by the platform, where available.
  CodecAudioLimits platform_limits;
};

/// @brief Video decoder discovery snapshot. The default query describes H.264.
/// @see VideoDecoder::QueryCapabilities(), VideoDecoder::Probe(), AudioDecoderCapabilities
struct VideoDecoderCapabilities {
  /// Discovery of a suitable decoder component.
  CodecSupport availability = CodecSupport::Unknown;
  /// Hardware acceleration availability, when reliably known; not a later session's implementation identity.
  CodecSupport hardware_acceleration = CodecSupport::Unknown;
  /// Optional diagnostic about unavailable or incomplete discovery.
  std::string diagnostic;
  /// Candidate CPU output layouts. Actual output negotiation remains part of decoding.
  std::vector<CodecCapability<VideoPixelFormat>> pixel_formats;
  /// H.264 profile candidates. Empty for other codecs.
  std::vector<CodecCapability<H264Profile>> profiles;
  /// Fixed coded-picture bounds imposed by this library.
  CodecVideoLimits library_limits;
  /// Bounds actually reported by the platform, where available.
  CodecVideoLimits platform_limits;
};

/// @brief H.264 encoder profile and independently described B-picture control policies.
///
/// A supported policy does not require the encoder to produce B pictures. Profile and all selected controls must
/// still pass a concrete Probe(). The library's maximum numeric B bound is 16; platform limits can be smaller.
struct H264EncoderProfileCapabilities {
  /// Requested stream profile.
  H264Profile profile = H264Profile::Baseline;
  /// Knowledge about the profile independently of a particular size/rate/control combination.
  CodecSupport support = CodecSupport::Unknown;
  /// Ability to request max_b_frames = 0 for this profile.
  CodecSupport no_b_frames = CodecSupport::Unknown;
  /// Ability to request max_b_frames = std::nullopt for this profile.
  CodecSupport automatic_b_frames = CodecSupport::Unknown;
  /// Ability to request a positive numeric consecutive B-picture upper bound for this profile.
  CodecSupport bounded_b_frames = CodecSupport::Unknown;
  /// Known ceiling usable by this adapter, including its policy limits. Zero means no positive bound is usable.
  /// An empty value means the ceiling is unknown, independently of bounded_b_frames.
  std::optional<std::uint32_t> maximum_b_frames;
};

/// @brief Video encoder discovery snapshot. The default query describes CPU H.264.
/// @see VideoEncoder::QueryCapabilities(), VideoEncoder::Probe(), AudioDecoderCapabilities
struct VideoEncoderCapabilities {
  /// Discovery of a suitable encoder component.
  CodecSupport availability = CodecSupport::Unknown;
  /// Hardware acceleration availability, when reliably known; not a later session's implementation identity.
  CodecSupport hardware_acceleration = CodecSupport::Unknown;
  /// Optional diagnostic about unavailable or incomplete discovery.
  std::string diagnostic;
  /// Candidate CPU input layouts. Layout conversion does not change the configured color values.
  std::vector<CodecCapability<VideoPixelFormat>> pixel_formats;
  /// H.264 profiles and their B-picture policies. Empty for other codecs.
  std::vector<H264EncoderProfileCapabilities> profiles;
  /// Fixed input-picture, rate, and bitrate bounds imposed by this library.
  CodecVideoLimits library_limits;
  /// Bounds actually reported by the platform, where available.
  CodecVideoLimits platform_limits;
};

/// @brief Fixed configuration for encoding video frames to H.264, HEVC, VP8, VP9, AV1, or ProRes.
///
/// Supply even dimensions in [2, 8192], a full visible rectangle, square pixels, no rotation, and SDR color facts.
/// Every submitted frame must match input. CPU plane strides may differ. CPU H.264 and HEVC Main take I420 or NV12.
/// CPU HEVC Main10 and AV1 Main 10 take P010. VP8, VP9 profile 0, and AV1 Main 8 take CPU NV12 or I420.
/// On macOS, ProRes 422 takes CPU P210 and ProRes 4444 takes CPU Ayuv16. Both ProRes layouts use video-range YUV.
/// Probe the concrete codec, storage, layout, dimensions, rate, and B-picture policy.
/// @see VideoEncoder::Create(), VideoEncoder::Probe(), VideoEncodeFormat
struct VideoEncoderConfig {
  /// Required geometry, pixel layout, and SDR color metadata. The default unset VideoFormat is invalid.
  VideoFormat input;
  /// Positive numerator of the expected frame rate. This guides rate control; input PTS remains authoritative.
  std::uint32_t frame_rate_numerator = 30;
  /// Positive denominator; 30000/1001 represents approximately 29.97 frames/second. The ratio cannot exceed 240 fps.
  std::uint32_t frame_rate_denominator = 1;
  /// Target average bitrate for H.264, HEVC, VP8, VP9, and AV1, in bits per second in [1, INT32_MAX]. The encoder may adjust it.
  std::uint32_t bitrate = 4'000'000;
  /// Requested H.264 profile. HEVC and AV1 derive the profile or depth from input.pixel_format.
  H264Profile profile = H264Profile::High;
  /// H.264, HEVC, VP8, VP9, and AV1 target distance between random-access pictures, in [1, INT32_MAX]. Encoders may insert them earlier.
  /// This is a rate-control request, not an exact frame boundary guarantee.
  std::uint32_t key_frame_interval = 60;
  /// Zero forbids B pictures; a positive value up to 16 bounds consecutive B pictures without requiring their use.
  /// An empty value permits platform selection within the bounded processing window. Baseline rejects positive values.
  /// Platforms that cannot enforce a requested numeric bound return Unsupported. VP8, VP9, AV1, and ProRes
  /// accept zero or an empty value.
  std::optional<std::uint32_t> max_b_frames = 0;
  /// Hard bound in [1, INT32_MAX] on one output packet, after NAL normalization for H.264/HEVC. Defaults to 4 MiB.
  /// Output storage is reserved before submission, then reduced to the actual packet size. Oversize output fails.
  std::size_t max_packet_bytes = 4 * 1024 * 1024;
  /// Maximum copied input and retained output. Input must fit one packed frame. Output needs at least two full
  /// packet reservations, or max_b_frames + 2 when an explicit positive bound is requested. Platform delay may
  /// require a larger window. Defaults: four inputs/64 MiB and eight outputs/32 MiB; allocations are demand-driven.
  /// Returned slices retain their entire originating packet credit across resets. Platform storage is additional.
  QueueLimits limits{4, 64 * 1024 * 1024, 8, 32 * 1024 * 1024};
  /// Optional coalesced signal for readiness, output, returned capacity, or an asynchronous error.
  /// Schedule application work to drain TryRead() and retry pending input until no further progress is possible.
  /// This callback runs outside library locks and may call Close(). Return promptly without throwing or waiting.
  /// Use owned or weak captures that remain safe if initialization runs before Create() returns.
  std::function<void()> wakeup;
  /// Optional final result after platform release, admitted wakeup return, and desktop/mobile worker exit.
  /// On Web it runs on the owning event loop after retirement. Held packet bytes do not delay it. A cleanup failure
  /// is separate from an encoding failure; unsafe outstanding platform work leaves completion pending.
  /// Return promptly without throwing or waiting. Use owned or weak captures that survive retirement.
  std::function<void(CodecResult<void>)> cleanup_completed;
  /// CodecId::H264, CodecId::Hevc, CodecId::Vp9, CodecId::Av1, or CodecId::ProRes. Defaults to H.264.
  CodecId codec = CodecId::H264;
  /// Selects submitted frame storage. Platform SDR input takes NV12 on macOS, iOS, and Windows, and Opaque on Android
  /// and Web. Create, use, and release Web platform encoders and their input frames on the browser main thread.
  /// Check the complete configuration with Probe().
  VideoStorage input_storage = VideoStorage::Cpu;
  /// ProRes MOV sample entry. Use apco, apcs, apcn, or apch for 422, and ap4h or ap4x for 4444.
  /// An empty entry selects standard 422 (apcn). Leave empty for the other codecs.
  std::string prores_sample_entry;
  /// Rate control for H.264, HEVC, VP8, VP9, or AV1. Unsupported explicit modes fail with Unsupported.
  VideoBitrateMode bitrate_mode = VideoBitrateMode::Automatic;
  /// Optional peak rate in bits per second, at least bitrate and at most INT32_MAX.
  /// Applies to variable or automatic rate control over the encoder's rate-control window.
  /// It does not limit individual packets. Unsupported peak controls fail with Unsupported.
  std::optional<std::uint32_t> peak_bitrate;
  /// Favor timely encoding over compression efficiency where supported. The session still requires
  /// one output picture per accepted input and reports a dropped picture as an error.
  bool realtime = false;
  /// Implementation preference. Storage, format support, and pixel fidelity take precedence.
  VideoAcceleration acceleration = VideoAcceleration::Automatic;
};

/// @brief Video configuration emitted before its dependent access units.
///
/// Coded bounds may include padding beyond visible. Use these bounds when configuring VideoDecoder.
/// For H.264 and HEVC the configuration record carries the stream profile, bit depth, and any color signaling.
/// H.264 and HEVC validate requested SDR color signaling against the emitted configuration.
/// Initialization data carries the platform-selected level; there is no separate level request in this API.
/// @see VideoEncodeOutput, VideoDecoderConfig
struct VideoEncodeFormat {
  /// Actual coded luma width, including any padding outside the visible picture.
  std::uint32_t width = 0;
  /// Actual coded luma height, including any padding outside the visible picture.
  std::uint32_t height = 0;
  /// Visible input picture within the coded bounds.
  VideoRectangle visible;
  /// AVCDecoderConfigurationRecord or HEVCDecoderConfigurationRecord of at most 64 KiB.
  /// AVC and HEVC use out-of-band parameter sets and four-byte NAL lengths. AV1 emits an AV1CodecConfigurationRecord.
  /// VP8, VP9, and ProRes emit empty records.
  Bytes initialization_data;
  /// Codec used by the configuration record and following access units.
  CodecId codec = CodecId::H264;
  /// MOV sample entry for ProRes output. Empty for other codecs.
  std::string sample_entry;
  /// @brief Compares all stored video format fields.
  /// @return True when all stored fields match.
  bool operator==(const VideoEncodeFormat&) const = default;
};

/// @brief Configuration for encoding interleaved PCM to AAC-LC, ALAC, Opus, Vorbis, FLAC, or MP3 packets.
///
/// Input retains its sample rate and channel layout. Output contains complete codec packets and a separate
/// stream description. Probe the concrete configuration before creating a session.
/// @see AudioEncoder::Create(), AudioEncoder::Probe(), AudioEncodeFormat
struct AudioEncoderConfig {
  /// Required interleaved PCM format. AAC-LC uses S16 mono/stereo at 44100 or 48000 Hz.
  /// ALAC encodes S16 mono, stereo, or Surround51Back at 8000 to 192000 Hz without resampling or padding.
  /// Opus uses S16 at 48000 Hz and produces one 20 ms packet per 960 samples per channel. Platform Opus
  /// encoders take mono or stereo. The optional libopus encoder also takes Surround51Back and Surround71.
  /// Vorbis accepts S16 or F32 in those four layouts. Probe the sample rate and nominal bitrate together.
  /// MP3 uses S16 mono/stereo at 32000, 44100, or 48000 Hz. FLAC supports the defined speaker layouts
  /// from 8000 to 192000 Hz within the FLAC Streamable Subset. Rates above 65535 Hz must be multiples of 10 Hz.
  /// FLAC encodes S16 as 16-bit PCM or rounds finite F32 samples to signed 24-bit PCM with saturation at
  /// the endpoints. Every submitted frame must match this format.
  AudioFormat input;
  /// Target bits per second for AAC-LC, Opus, or Vorbis, or a supported MPEG-1 Layer III CBR bitrate for MP3.
  /// Defaults to 128000. Opus accepts targets from 6000 to 510000 subject to platform support.
  /// AAC and Opus encoders may negotiate a different bitrate. FLAC and ALAC ignore this value.
  std::uint32_t bitrate = 128000;
  /// Bounds on copied PCM and compressed output. Input needs one slot and one sample frame of bytes.
  /// Output needs at least 16 slots and 1 MiB. Each pending packet reserves 64 KiB before platform work,
  /// including encoder delay and drain output; returned packets retain only their actual byte charge.
  /// A separate PCM assembly buffer holds 960 samples per channel for Opus, 1024 for AAC-LC, Vorbis, and FLAC,
  /// 1152 for MP3, or 4096 for ALAC. Vorbis output packet lengths depend on adjacent analysis windows.
  /// Backend scratch is bounded separately.
  /// Defaults are 48 input slots, 256 KiB copied PCM, 48 output slots, and 3 MiB compressed output reservations.
  /// Held output shares the same pool across resets. See QueueLimits for retained-storage accounting.
  QueueLimits limits{48, 256 * 1024, 48, 3 * 1024 * 1024};
  /// Optional coalesced signal for readiness, output, returned queue capacity, or an asynchronous error.
  /// Schedule application work to drain TryRead() and retry pending PCM until no further progress is possible.
  /// This callback may call Close(). It must return promptly without throwing or waiting for encoder work.
  /// Use owned or weak captures that remain safe if initialization runs before Create() returns.
  std::function<void()> wakeup;
  /// Optional final callback delivered once when teardown completes after Close(), destruction, or fatal failure.
  /// It follows all admitted wakeups and, on desktop and mobile platforms, the exit of the session's worker.
  /// Success confirms platform resources have been released or safely detached at the codec API boundary.
  /// The driver or browser can reclaim its own storage later. Failure reports a cleanup error independently of
  /// any encoding error. Platform work that cannot safely be retired leaves it pending.
  /// Retained encoded packets remain readable and do not delay completion. Return promptly without throwing.
  std::function<void(CodecResult<void>)> cleanup_completed;
  /// Codec for the output access units. Defaults to AAC-LC. Vorbis, FLAC, and MP3 require their optional encoder backends.
  CodecId codec = CodecId::Aac;
};

/// @brief Stream description preceding the first encoded audio packet, including after Reset().
///
/// The configuration remains fixed for one stream. Supply initialization_data to AudioDecoderConfig when decoding
/// the emitted packets. Use MediaMuxer to add file headers, tags, and seek information.
/// @see AudioEncodeOutput, AudioEncoderConfig, AudioDecoderConfig
struct AudioEncodeFormat {
  /// Encoded sample rate, equal to the configured PCM rate.
  std::uint32_t sample_rate = 0;
  /// Encoded speaker layout, equal to the configured PCM layout.
  AudioChannelLayout channel_layout = AudioChannelLayout::Stereo;
  /// Two-byte AudioSpecificConfig for AAC-LC, 24-byte ALACSpecificConfig for ALAC, or the 34-byte
  /// STREAMINFO payload for FLAC. OpusHead includes the encoder pre-skip and the multichannel mapping
  /// for family one. Vorbis uses three Xiph-laced headers. MP3 leaves this empty.
  Bytes initialization_data;
  /// Codec of the initialization data and following packets.
  CodecId codec = CodecId::Aac;

  /// @brief Compares the codec, sample rate, channel layout, and initialization bytes.
  /// @return True if all fields are equal.
  bool operator==(const AudioEncodeFormat&) const = default;
};

/// @brief Sample accounting emitted once after all packets of a successful drain.
///
/// Counts are samples per channel, not interleaved channel values. The encoder emits complete access units and
/// reports any known leading delay and trailing padding separately. Unknown trim values remain absent; zero means
/// a known absence of trimming. An empty stream has no input_start and reports zero for every count and trim value.
/// Reset discards accounting for the retired stream. A failed or closed stream does not emit a successful summary.
/// @see AudioEncoder::Finish(), AudioEncodeOutput
struct AudioEncodeSummary {
  /// First accepted PTS normalized to the sample grid; absent for an empty stream.
  std::optional<MediaTimestamp> input_start;
  /// Total accepted samples per channel, excluding any library tail fill.
  std::uint64_t input_samples = 0;
  /// Total samples represented by the emitted access units, including delay and tail padding.
  std::uint64_t encoded_samples = 0;
  /// Leading encoder delay in samples per channel, when reported reliably by the platform encoder.
  /// For Opus this equals the pre-skip in OpusHead. Unknown is distinct from zero.
  std::optional<std::uint64_t> priming_samples;
  /// Trailing padding in samples per channel, including library tail fill, when platform trim information permits
  /// exact accounting. The encoder can derive this from a known leading delay and the final sample totals.
  /// When both trim values are known, encoded_samples - priming_samples - padding_samples == input_samples.
  std::optional<std::uint64_t> padding_samples;
};

/// @brief End of a successfully drained stream.
///
/// A codec session emits this once after Finish() and all delayed output. An audio encoder emits its sample summary
/// immediately before this event. The session remains open for Reset() or Close().
/// @see AudioDecoder::Finish(), VideoDecoder::Finish(), AudioEncoder::Finish(), VideoEncoder::Finish()
struct EndOfStream {};

/// @brief One audio output event from TryRead().
///
/// AudioFormat precedes the first frame using a new PCM format, including the first frame after Reset().
/// Each AudioFrame also carries its format. EndOfStream follows the last frame of a successful drain.
using AudioDecodeOutput = std::variant<AudioFormat, AudioFrame, EndOfStream>;

/// @brief One video output event from TryRead().
///
/// VideoFormat precedes the first frame using a new layout or presentation description, including after Reset().
/// VideoFrame events follow presentation order. Each carries its format. EndOfStream follows a successful drain.
using VideoDecodeOutput = std::variant<VideoFormat, VideoFrame, EndOfStream>;

/// @brief One audio encoding event from TryRead().
///
/// AudioEncodeFormat precedes its dependent packets, including after Reset(). Each EncodedPacket contains one
/// complete codec packet without container framing. AudioEncodeSummary follows the last packet, then
/// EndOfStream appears once. Empty input produces a zero-count summary and EndOfStream without packets; a format
/// event can also be available if the platform encoder reports its configuration before receiving PCM.
/// @see AudioEncoder::TryRead(), AudioEncodeSummary
using AudioEncodeOutput = std::variant<AudioEncodeFormat, EncodedPacket, AudioEncodeSummary, EndOfStream>;

/// @brief A video configuration, retained coded access unit, or successful end of the stream.
///
/// Format precedes dependent packets, including after Reset(). Each packet represents one input picture.
/// H.264 and HEVC use four-byte big-endian NAL lengths. Output follows decode order. B pictures can reorder PTS.
/// EndOfStream appears once after all accepted pictures. A failed or closed stream emits no successful end.
/// @see VideoEncoder::TryRead(), VideoEncodeFormat
using VideoEncodeOutput = std::variant<VideoEncodeFormat, EncodedPacket, EndOfStream>;

/// @brief Move-only AAC-LC, ALAC, Opus, Vorbis, FLAC, or MP3 decoder with bounded queues and retained PCM output.
///
/// The returned handle owns the session. On desktop and mobile platforms, queue and control calls may run concurrently on a live
/// handle. On Web, use the JavaScript event loop that created the session. Move or destroy a handle only after its
/// concurrent callers have stopped. Codec operations can copy bytes and acquire locks, so schedule them outside hard
/// real-time callbacks.
///
/// Callbacks for one session are serialized and dispatched outside library locks. Each desktop or mobile session runs codec
/// work and wakeups on its own worker. Cleanup completion is dispatched after that worker exits. These callbacks
/// may race the return of Create() or a control call. On Web both callbacks run on the owning event loop.
///
/// An asynchronous initialization or decoding failure starts teardown. TryRead() and TrySubmit() report that
/// failure until Close() changes the session to Closed. The optional cleanup callback reports teardown separately.
/// @see AudioDecoderConfig, VideoDecoder
class AudioDecoder final {
public:
  /// @brief Validates the configuration and schedules platform initialization.
  /// @param config Codec setup data, PCM format, queue limits, and optional callbacks, copied for the session.
  /// @return An owning decoder handle on success. Initialization may still be pending, in which case TrySubmit()
  /// returns WouldBlock. A synchronous Failure returns a CodecError and schedules no callbacks.
  /// @see Probe(), TryRead(), AudioDecoderConfig::wakeup
  static CodecResult<AudioDecoder> Create(const AudioDecoderConfig& config);

  /// @brief Tests the configuration asynchronously by initializing and releasing an independent platform codec.
  ///
  /// The probe uses its own completion. A later Create() acquires its own resources and validates input during decode.
  /// @param config Configuration to probe. The wakeup and cleanup_completed fields are ignored.
  /// @param completion Optional callback invoked once when the probe finishes, with success or a CodecError.
  /// On desktop and mobile platforms it is dispatched after the probe worker exits; on Web it runs on the owning event loop.
  /// It must return promptly without throwing or waiting for decoder work.
  static void Probe(const AudioDecoderConfig& config, std::function<void(CodecResult<void>)> completion);

  /// @brief Asynchronously discovers the current adapter's AAC-LC decoding capabilities without decoding input.
  /// @param completion Optional callback invoked once with an owned snapshot or a query error. It runs after the
  /// independent native worker exits, or asynchronously on the creating Web event loop. Return promptly without
  /// throwing or waiting. No Runtime, window, Install(), or live decoder is required.
  /// A successful query may report Unsupported or Unknown availability. Unknown fields remain unknown; supported
  /// options and bounds do not guarantee a combined configuration or reserve resources for Create().
  /// @throws std::bad_alloc If query-state allocation fails before scheduling; no callback is scheduled.
  /// @throws std::system_error If a native worker cannot start; no callback is scheduled.
  /// @see AudioDecoderCapabilities, Probe(), CodecSupport
  static void QueryCapabilities(std::function<void(CodecResult<AudioDecoderCapabilities>)> completion);

  /// @brief Checks for a decoder using a representative configuration of the requested audio codec.
  /// @param codec Aac, Opus, Vorbis, Alac, Flac, or Mp3. Ac3, Eac3, and Dts report Unsupported.
  /// @param completion Optional callback with the delivery and lifetime contract of the AAC query above.
  /// A rejected reference configuration leaves availability unknown. Use Probe() for the actual stream and PCM format.
  static void QueryCapabilities(CodecId codec, std::function<void(CodecResult<AudioDecoderCapabilities>)> completion);

  /// @brief Transfers ownership of the session and its callbacks. The source handle then behaves as closed.
  AudioDecoder(AudioDecoder&&) noexcept;

  /// @brief Retires the destination's previous session and takes ownership of the source session.
  /// @return This handle. The source handle of a transfer then behaves as closed.
  AudioDecoder& operator=(AudioDecoder&&) noexcept;

  AudioDecoder(const AudioDecoder&) = delete;
  AudioDecoder& operator=(const AudioDecoder&) = delete;

  /// @brief Retires the session as in Close(). Internal state remains alive through asynchronous teardown.
  ~AudioDecoder();

  /// @brief Queues one complete audio access unit without waiting for platform decoding.
  /// @param packet Complete access unit with a nonempty payload and valid timing. Submit packets in decode order
  /// with nondecreasing PTS and keep the bytes unchanged until the call returns.
  /// @return Accepted after consuming the packet. WouldBlock leaves it unconsumed while startup or reset is pending
  /// or input capacity is exhausted. Failure reports packet rejection, InvalidState while draining or ended,
  /// Closed after retirement or on a moved-from handle, or the recorded operational error after fatal failure.
  /// A packet rejected by synchronous validation leaves the decoder available for valid input.
  /// @see EncodedPacket, SubmitStatus, TryRead()
  CodecResult<SubmitStatus> TrySubmit(const EncodedPacket& packet);

  /// @brief Removes the next output event without waiting for platform decoding.
  ///
  /// A format event precedes its dependent frames. Retain a frame or plane by copying or moving its value.
  /// @return Failure with the recorded operational error or Closed. On success, std::nullopt means no event is
  /// available. An engaged value carries one AudioFormat, AudioFrame, or EndOfStream. EndOfStream is consumed
  /// once per successful drain. Later reads return an empty optional until a new stream starts or the session closes.
  ///
  /// This consumer uses the format stored on each frame. Its success value indicates whether it read EndOfStream.
  /// @code{.cpp}
  /// using namespace huxerui::media;
  /// CodecResult<bool> DrainAudio(AudioDecoder& decoder,
  ///     const std::function<void(const AudioFrame&)>& consume) {
  ///   for (;;) {
  ///     auto result = decoder.TryRead();
  ///     if (!result.Succeeded()) return CodecResult<bool>::Failure(result.Error());
  ///     if (!result.Value()) return CodecResult<bool>::Success(false);
  ///     const auto& output = *result.Value();
  ///     if (const auto* frame = std::get_if<AudioFrame>(&output)) consume(*frame);
  ///     else if (std::holds_alternative<EndOfStream>(output)) return CodecResult<bool>::Success(true);
  ///   }
  /// }
  /// @endcode
  CodecResult<std::optional<AudioDecodeOutput>> TryRead();

  /// @brief Seals input and starts an asynchronous drain of accepted packets.
  ///
  /// Read remaining frames and then EndOfStream through TryRead(). Held output can delay the drain until capacity
  /// is released. Further submissions return InvalidState while draining or ended. The session remains open for Reset().
  /// @return Success when the drain is requested, already pending, or complete. InvalidState during startup or
  /// reset or after a fatal error. Closed after retirement or on a moved-from handle.
  CodecResult<void> Finish();

  /// @brief Discards pending input and output and schedules a fresh stream with the same configuration.
  ///
  /// The discard takes effect on acceptance, including during a drain. Frames already returned or acquired by a
  /// concurrent read before the reset remain readable and hold their reservations. TrySubmit() returns WouldBlock
  /// until platform recreation finishes. Read any recreation error with TryRead(). Use Create() for a new configuration.
  /// @return Success when the reset is accepted or already pending. InvalidState during startup or after a fatal
  /// error. Closed after retirement or on a moved-from handle.
  CodecResult<void> Reset();

  /// @brief Immediately retires the session and schedules asynchronous teardown.
  ///
  /// Safe to repeat or call from wakeup. Retirement ends further input, reads, and wakeup admission. A wakeup
  /// admitted before retirement may still run after return. Use cleanup_completed to observe platform release and
  /// callback quiescence before retiring state used by wakeup. Allow the final callback to return and fence all
  /// codec work before unloading the module or terminating its worker.
  /// @see AudioDecoderConfig::cleanup_completed
  void Close() noexcept;

private:
  explicit AudioDecoder(std::shared_ptr<detail::DecoderState<AudioDecodeOutput>> state);
  std::shared_ptr<detail::DecoderState<AudioDecodeOutput>> state_;
};

/// @brief Move-only video decoder with bounded queues and retained video frames.
///
/// Submit complete picture packets in decode order, starting with a key-marked random-access packet.
/// Output arrives in presentation order. Backends that need a 16-frame reordering window can hold frames until more input
/// arrives or Finish() drains it. Android MediaCodec publishes surface output in presentation order.
/// See AudioDecoder for the shared execution, callback, and handle ownership contract.
/// @see VideoDecoderConfig, VideoFrame, AudioDecoder
class VideoDecoder final {
public:
  /// @brief Validates the video configuration and schedules platform initialization.
  /// @param config Codec identifier, initialization data, coded bounds, layout, limits, and callbacks, copied for the session.
  /// @return An owning decoder handle on success. TrySubmit() can return WouldBlock while initialization is pending.
  /// A synchronous Failure returns a CodecError and schedules no callbacks.
  /// @see Probe(), TryRead(), VideoDecoderConfig::wakeup
  static CodecResult<VideoDecoder> Create(const VideoDecoderConfig& config);

  /// @brief Tests platform initialization and release for the supplied video configuration asynchronously.
  /// @param config Configuration to probe. The wakeup and cleanup_completed fields are ignored.
  /// @param completion Optional callback invoked once when the probe finishes, with success or a CodecError.
  /// On desktop and mobile platforms it is dispatched after the probe worker exits; on Web it runs on the owning event loop.
  /// It must return promptly without throwing or waiting for decoder work.
  /// @see AudioDecoder::Probe()
  static void Probe(const VideoDecoderConfig& config, std::function<void(CodecResult<void>)> completion);

  /// @brief Asynchronously discovers the current adapter's H.264 decoding capabilities without decoding input.
  /// @param completion Optional owned-snapshot or query-error callback with the execution, lifetime, and exception
  /// contract of AudioDecoder::QueryCapabilities(). Input still requires valid avcC and complete access units.
  /// @see VideoDecoderCapabilities, Probe(), AudioDecoder::QueryCapabilities()
  static void QueryCapabilities(std::function<void(CodecResult<VideoDecoderCapabilities>)> completion);

  /// @brief Discovers candidates for a selected codec. Unknown entries require a concrete Probe().
  /// @param codec H264 (default), Hevc, Vp8, Vp9, Av1, or ProRes. Video profiles describe H.264 only.
  /// @param completion Asynchronous callback with the same lifetime and threading rules as QueryCapabilities().
  static void QueryCapabilities(CodecId codec, std::function<void(CodecResult<VideoDecoderCapabilities>)> completion);

  /// @brief Transfers ownership of the session and its callbacks. The source handle then behaves as closed.
  VideoDecoder(VideoDecoder&&) noexcept;

  /// @brief Retires the destination's previous session and takes ownership of the source session.
  /// @return This handle. The source handle of a transfer then behaves as closed.
  VideoDecoder& operator=(VideoDecoder&&) noexcept;

  VideoDecoder(const VideoDecoder&) = delete;
  VideoDecoder& operator=(const VideoDecoder&) = delete;

  /// @brief Retires the session as in Close(). Internal state remains alive through asynchronous teardown.
  ~VideoDecoder();

  /// @brief Queues one complete picture packet without waiting for platform decoding.
  /// @param packet Packet in decode order with valid timing. AVC and HEVC NAL lengths match initialization_data.
  /// VP8 and VP9 packets may carry reference-only frames. VP9 superframes can contain up to one visible picture.
  /// AV1 uses one temporal unit per packet with at most one visible picture. An AV1 key packet carries an
  /// in-band sequence header before its first frame, a displayed key frame.
  /// ProRes uses one complete frame, including the frame header, per packet.
  /// The first packet after creation or reset must be a random-access packet and set key_frame.
  /// AVC/HEVC parameter sets may repeat in packets. Changes require a marked random-access picture
  /// within the configured bounds. The decoder drains preceding pictures before applying a change.
  /// At HEVC CRA or BLA startup, non-decodable RASL packets are accepted without producing frames.
  /// Keep bytes unchanged until return.
  /// @return Accepted after consuming the packet. WouldBlock leaves it unconsumed while startup or reset is pending
  /// or input capacity is exhausted. Failure reports packet rejection, InvalidState while draining or ended,
  /// Closed after retirement or on a moved-from handle, or the recorded operational error after fatal failure.
  /// @see EncodedPacket, SubmitStatus, AudioDecoder::TrySubmit()
  CodecResult<SubmitStatus> TrySubmit(const EncodedPacket& packet);

  /// @brief Removes the next output event without waiting for platform decoding or reordering.
  /// @return Failure with the recorded operational error or Closed. On success, std::nullopt means no event is
  /// available. An engaged value carries one VideoFormat, VideoFrame, or EndOfStream. Format events precede
  /// their dependent frames. EndOfStream is delivered once per successful drain, then reads are empty.
  /// @see VideoDecodeOutput, VideoFrame, AudioDecoder::TryRead()
  CodecResult<std::optional<VideoDecodeOutput>> TryRead();

  /// @brief Seals input and asynchronously drains platform and reordered frames before EndOfStream.
  ///
  /// Continue reading and releasing frames to allow the drain to complete. The session remains open for Reset().
  /// @return Success when the drain is requested, already pending, or complete. InvalidState during startup or
  /// reset or after a fatal error. Closed after retirement or on a moved-from handle.
  /// @see AudioDecoder::Finish()
  CodecResult<void> Finish();

  /// @brief Discards pending input and output and schedules a fresh stream with the same video configuration.
  ///
  /// Previously returned frames retain storage and reservations. TrySubmit() returns WouldBlock until the new
  /// stream is ready. Start it with a key-marked random-access packet as described in TrySubmit().
  /// Use Create() to change coded bounds or initialization data.
  /// @return Success when the reset is accepted or already pending. InvalidState during startup or after a fatal
  /// error. Closed after retirement or on a moved-from handle.
  /// @see AudioDecoder::Reset()
  CodecResult<void> Reset();

  /// @brief Immediately retires the session and schedules asynchronous teardown.
  ///
  /// Safe to repeat or call from wakeup. Earlier admitted callbacks may still run after return. Observe platform
  /// release and callback quiescence through cleanup_completed. Previously returned CPU frames remain readable.
  /// @see VideoDecoderConfig::cleanup_completed, AudioDecoder::Close()
  void Close() noexcept;

private:
  explicit VideoDecoder(std::shared_ptr<detail::DecoderState<VideoDecodeOutput>> state);
  std::shared_ptr<detail::DecoderState<VideoDecodeOutput>> state_;
  friend struct detail::VideoDecoderAccess;
};

/// @brief Move-only audio encoder with bounded queues and independently retained compressed output.
///
/// Submit contiguous interleaved PCM and drain encoded packets through TryRead(). The returned handle owns
/// the session. No Runtime, window, capture source, or playback device is required.
///
/// On desktop and mobile platforms, queue and control calls may run concurrently on a live handle. On Web, use the JavaScript
/// event loop that created the session. Move or destroy a handle only after its concurrent callers have stopped.
/// Codec operations can copy bytes and acquire locks, so schedule them outside hard real-time callbacks.
///
/// Callbacks for one session are serialized and dispatched outside library locks. Each desktop or mobile session runs codec
/// work and wakeups on its own worker; cleanup completion follows that worker's exit. On Web both callbacks run on
/// the owning event loop. Callbacks may race the return of Create() or a control call.
///
/// An asynchronous initialization or encoding failure starts teardown. TryRead() and TrySubmit() report that
/// failure until Close() changes the session to Closed. The optional cleanup callback reports teardown separately.
/// @see AudioEncoderConfig, AudioEncodeOutput, AudioDecoder
class AudioEncoder final {
public:
  /// @brief Validates the configuration and schedules platform initialization.
  /// @param config PCM format, target bitrate, queue limits, and optional callbacks, copied for the session.
  /// @return An owning encoder handle on success. Platform initialization may still be pending, in which case
  /// TrySubmit() returns WouldBlock. A synchronous Failure returns a CodecError and schedules no callbacks.
  /// Platform capability or initialization errors are subsequently reported through TryRead() and TrySubmit().
  /// @see Probe(), TryRead(), AudioEncoderConfig::wakeup
  static CodecResult<AudioEncoder> Create(const AudioEncoderConfig& config);

  /// @brief Tests the configuration asynchronously by initializing and releasing an independent platform encoder.
  ///
  /// Probe does not reserve resources for a later Create() or encode PCM. Platform output negotiation can still
  /// fail when a session starts processing input.
  /// @param config Configuration to probe. The wakeup and cleanup_completed fields are ignored.
  /// @param completion Optional callback invoked once when the probe finishes, with success or a CodecError.
  /// On desktop and mobile platforms it is dispatched after the probe worker exits; on Web it runs on the owning event loop.
  /// It must return promptly without throwing or waiting for encoder work.
  /// @see Create(), AudioEncoderConfig
  static void Probe(const AudioEncoderConfig& config, std::function<void(CodecResult<void>)> completion);

  /// @brief Asynchronously discovers the current adapter's AAC-LC encoding capabilities without encoding input.
  /// @param completion Optional owned-snapshot or query-error callback with the execution, lifetime, and exception
  /// contract of AudioDecoder::QueryCapabilities(). Probe the selected format and bitrate together before Create().
  /// @see AudioEncoderCapabilities, Probe(), AudioDecoder::QueryCapabilities()
  static void QueryCapabilities(std::function<void(CodecResult<AudioEncoderCapabilities>)> completion);

  /// @brief Discovers candidates for a selected codec. Unknown entries require a concrete Probe().
  /// @param codec Aac (default), Alac, Opus, Vorbis, Flac, or Mp3. Missing optional encoders report Unsupported.
  /// @param completion Asynchronous callback with the same lifetime and threading rules as QueryCapabilities().
  static void QueryCapabilities(CodecId codec, std::function<void(CodecResult<AudioEncoderCapabilities>)> completion);

  /// @brief Transfers ownership of the session and its callbacks. The source handle then behaves as closed.
  AudioEncoder(AudioEncoder&&) noexcept;

  /// @brief Retires the destination's previous session and takes ownership of the source session.
  /// @return This handle. The source handle of a transfer then behaves as closed.
  AudioEncoder& operator=(AudioEncoder&&) noexcept;

  AudioEncoder(const AudioEncoder&) = delete;
  AudioEncoder& operator=(const AudioEncoder&) = delete;

  /// @brief Retires the session as in Close(). Internal state remains alive through asynchronous teardown.
  ~AudioEncoder();

  /// @brief Queues one contiguous PCM interval without waiting for platform encoding.
  /// @param frame Valid AudioFrame with the configured format and a positive sample count. Keep the used plane
  /// bytes unchanged until return. PTS is rounded to the configured sample grid, using MediaTimestamp::Rescale();
  /// every frame after the first must begin immediately after the preceding accepted frame on that grid.
  /// Frames may contain any positive sample count that fits the input byte limit.
  /// @return Accepted after copying the used PCM bytes. WouldBlock leaves the frame and timeline unconsumed while
  /// startup or reset is pending or copied-input capacity is exhausted. Failure reports invalid input, copy resource
  /// exhaustion, InvalidState while draining or ended, Closed after retirement or on a moved-from handle, or the
  /// recorded operational error after fatal failure. Synchronous input rejection leaves the encoder available for
  /// valid PCM. Source planes can be reused as soon as Accepted returns.
  /// @see AudioFrame::Validate(), SubmitStatus, TryRead()
  CodecResult<SubmitStatus> TrySubmit(const AudioFrame& frame);

  /// @brief Removes the next output event without waiting for platform encoding.
  ///
  /// Format precedes its dependent packets. Packet PTS uses the configured sample grid on the accepted input
  /// timeline, including any platform preroll before input_start. DTS remains absent when the platform encoder does not
  /// report it. Opus packets carry 960 samples. The first PTS is input_start minus the OpusHead pre-skip,
  /// possibly negative. Subsequent PTS values advance by 960 on the 48 kHz sample clock.
  /// The first Vorbis packet has zero duration and primes the decoder. Keep it before the first audible
  /// packet at the same PTS. Subsequent durations count overlap samples before final trim.
  /// ALAC packets carry up to 4096 samples, including the exact length of a short final block.
  /// AAC-LC packets carry 1024 samples. FLAC packets carry up to 1024, including an unpadded final
  /// block. MP3 packets carry 1152 samples and key_frame marks an independent bit-reservoir restart point.
  ///
  /// Returned packet bytes are immutable and remain readable across Reset(), Close(), and cleanup completion.
  /// Copies and arbitrary slices retain the entire originating packet reservation until the last reference is
  /// released. Held packets can delay further encoding when the output pool is full.
  /// @return Failure with the recorded operational error or Closed. On success, std::nullopt means no event is
  /// available, including while a reset is pending. An engaged value carries one AudioEncodeFormat, EncodedPacket,
  /// AudioEncodeSummary, or EndOfStream. Summary and EndOfStream are consumed once per successful drain. Later reads
  /// return an empty optional until a new stream starts or the session closes.
  /// @see AudioEncodeOutput, AudioEncodeSummary, Finish()
  CodecResult<std::optional<AudioEncodeOutput>> TryRead();

  /// @brief Seals input and starts an asynchronous drain of accepted PCM.
  ///
  /// A partial final AAC or Opus block is padded with silence. For Opus and Vorbis, hold the last packet until the
  /// summary arrives and store any trailing padding as ContainerPacket::discard_padding when muxing.
  /// MP3 reports the backend's delay and tail padding.
  /// The sample summary counts accepted PCM separately from coded samples. Read remaining packets, then one summary and one
  /// EndOfStream. Held output can delay the drain until capacity is released. Further submissions return
  /// InvalidState while draining or ended. The session remains open for Reset().
  /// @return Success when the drain is requested, already pending, or complete. InvalidState during startup or
  /// reset, the recorded operational error after fatal failure, or Closed after retirement or on a moved-from handle.
  /// @see AudioEncodeSummary, TryRead()
  CodecResult<void> Finish();

  /// @brief Discards pending input, output, and accounting and schedules a fresh stream with the same configuration.
  ///
  /// Discard takes effect on acceptance, including during a drain. Packets already returned or acquired by a
  /// concurrent read remain readable and hold their reservations. TrySubmit() returns WouldBlock until platform
  /// recreation finishes; TryRead() returns no stale events. Read recreation errors with TryRead(). The new stream
  /// can use a different starting PTS. Use Create() to change the PCM format, bitrate, or queue limits.
  /// @return Success when reset is accepted or already pending. InvalidState during startup or after a fatal
  /// error. Closed after retirement or on a moved-from handle.
  /// @see Create(), AudioEncoderConfig
  CodecResult<void> Reset();

  /// @brief Immediately retires the session and schedules asynchronous teardown.
  ///
  /// Safe to repeat or call from wakeup. Retirement ends further input, reads, and wakeup admission. A wakeup
  /// admitted before retirement may still run after return. Use cleanup_completed to observe platform release and
  /// callback quiescence before retiring state used by wakeup. Retained packet bytes do not delay completion.
  /// Allow the final callback to return and fence all codec work before unloading the module or terminating its worker.
  /// @see AudioEncoderConfig::cleanup_completed
  void Close() noexcept;

private:
  explicit AudioEncoder(std::shared_ptr<detail::AudioEncoderState> state);
  std::shared_ptr<detail::AudioEncoderState> state_;
};

/// @brief Move-only asynchronous H.264, HEVC, VP8, VP9, AV1, and ProRes encoder with bounded queues and retained packet bytes.
///
/// Submit pictures matching the configured storage and layout and drain access units through TryRead().
/// The codec owns its session and any platform input surface, independently of a Runtime or UI window.
///
/// On desktop and mobile platforms, queue and control calls may run concurrently on a live handle. On Web, use the
/// JavaScript event loop that created the session. Move or destroy a handle only after its concurrent callers have
/// stopped. Codec operations can copy pixels and acquire locks, so schedule them outside hard real-time callbacks.
///
/// Callbacks for one session are serialized and dispatched outside library locks. Each desktop or mobile session runs
/// codec work and wakeups on its own worker; cleanup completion follows that worker's exit. On Web both callbacks
/// run on the owning event loop. Callbacks may race the return of Create() or a control call.
///
/// An asynchronous initialization or encoding failure starts teardown. TryRead() and TrySubmit() report that
/// failure until Close() changes the session to Closed. The optional cleanup callback reports teardown separately.
/// @see VideoEncoderConfig, VideoEncodeOutput, AudioEncoder
class VideoEncoder final {
public:
  /// @brief Validates the configuration and schedules platform initialization.
  /// @param config Input format, encoding controls, queue limits, and optional callbacks, copied for the session.
  /// @return An owning encoder handle on success. Platform initialization may still be pending, in which case
  /// TrySubmit() returns WouldBlock. A synchronous Failure returns a CodecError and schedules no callbacks.
  /// Platform capability or initialization errors are subsequently reported through TryRead() and TrySubmit().
  /// @see Probe(), TryRead(), VideoEncoderConfig::wakeup
  static CodecResult<VideoEncoder> Create(const VideoEncoderConfig& config);

  /// @brief Tests the configuration asynchronously by initializing and releasing an independent platform encoder.
  ///
  /// Probe does not reserve resources for a later Create() or encode application pictures. Platform output
  /// negotiation can still fail when a session starts processing input.
  /// @param config Configuration to probe. The wakeup and cleanup_completed fields are ignored.
  /// @param completion Optional callback invoked once when the probe finishes, with success or a CodecError.
  /// On desktop and mobile platforms it is dispatched after the probe worker exits; on Web it runs on the owning event loop.
  /// It must return promptly without throwing or waiting for encoder work.
  /// @see Create(), VideoEncoderConfig
  static void Probe(const VideoEncoderConfig& config, std::function<void(CodecResult<void>)> completion);

  /// @brief Asynchronously discovers the current adapter's CPU H.264 encoding capabilities without encoding input.
  /// @param completion Optional owned-snapshot or query-error callback with the execution, lifetime, and exception
  /// contract of AudioDecoder::QueryCapabilities(). Probe profile, B policy, input geometry, rate, and bitrate together.
  /// @see VideoEncoderCapabilities, Probe(), AudioDecoder::QueryCapabilities()
  static void QueryCapabilities(std::function<void(CodecResult<VideoEncoderCapabilities>)> completion);

  /// @brief Discovers candidates for a selected codec. Unknown entries require a concrete Probe().
  /// @param codec H264 (default), Hevc, Vp8, Vp9, Av1, or ProRes. Video profiles describe H.264 only.
  /// @param completion Asynchronous callback with the same lifetime and threading rules as QueryCapabilities().
  static void QueryCapabilities(CodecId codec, std::function<void(CodecResult<VideoEncoderCapabilities>)> completion);

  /// @brief Transfers ownership of the session and its callbacks. The source handle then behaves as closed.
  VideoEncoder(VideoEncoder&&) noexcept;

  /// @brief Retires the destination's previous session and takes ownership of the source session.
  /// @return This handle. The source handle then behaves as closed.
  VideoEncoder& operator=(VideoEncoder&&) noexcept;

  VideoEncoder(const VideoEncoder&) = delete;
  VideoEncoder& operator=(const VideoEncoder&) = delete;

  /// @brief Retires the session as in Close(). Internal state remains alive through asynchronous teardown.
  ~VideoEncoder();

  /// @brief Queues one picture without waiting for platform encoding.
  /// @param frame Valid VideoFrame matching the configured input geometry, layout, and storage. Keep CPU planes
  /// stable through the call. For platform images, complete producer writes before submitting and keep the image
  /// immutable while retained. PTS must increase strictly in exact time and after microsecond rounding.
  /// Platform conversion and range limits are checked separately.
  /// Optional duration must be positive and representable when present. Variable frame intervals are allowed.
  /// @return Accepted after copying CPU samples or retaining the platform image. WouldBlock leaves the frame unconsumed
  /// while startup or reset is pending or input capacity is exhausted. Failure reports invalid input, resource
  /// exhaustion, InvalidState while draining or ended, Closed after retirement or on a moved-from handle, or the
  /// recorded operational error after fatal failure. Synchronous rejection leaves the session usable for valid
  /// input. Source planes can be reused as soon as Accepted returns.
  /// @see VideoFrame::Validate(), SubmitStatus, TryRead()
  CodecResult<SubmitStatus> TrySubmit(const VideoFrame& frame);

  /// @brief Removes the next output event without waiting for platform encoding.
  ///
  /// Format precedes its dependent packets. H.264 and HEVC packets contain one picture with four-byte NAL lengths
  /// in decode order. Their PTS may move backward with B pictures and their DTS uses available platform timing.
  /// VP8 and VP9 packets contain one visible picture, ProRes packets one frame, and AV1 packets one temporal unit.
  /// These codecs have increasing PTS and matching DTS.
  /// The original input PTS and supplied duration are restored to the corresponding picture.
  ///
  /// Returned packet bytes are immutable and remain readable across Reset(), Close(), and cleanup completion.
  /// Copies and arbitrary slices retain the entire originating packet reservation until the last reference is
  /// released. Held packets can delay further encoding when the output pool is full.
  /// @return Failure with the recorded operational error or Closed. On success, std::nullopt means no event is
  /// available, including while a reset is pending. An engaged value carries one VideoEncodeFormat, EncodedPacket,
  /// or EndOfStream. EndOfStream is consumed once per successful drain. Later reads return an empty optional until
  /// a new stream starts or the session closes.
  /// @see VideoEncodeOutput, VideoEncodeFormat, Finish()
  CodecResult<std::optional<VideoEncodeOutput>> TryRead();

  /// @brief Requests a new random-access picture as soon as the platform can produce one.
  ///
  /// Repeated pending requests may coalesce. The request does not promise a particular input frame or fixed
  /// response distance. Observe packet key_frame values to identify random access. Every ProRes frame is independent.
  /// @return Success when accepted in the running phase. Other phases report InvalidState, the recorded operational
  /// error, or Closed. Platform rejection is subsequently reported through TryRead() and TrySubmit().
  /// @see EncodedPacket::key_frame, VideoEncoderConfig::key_frame_interval
  CodecResult<void> RequestKeyFrame();

  /// @brief Seals input and drains all accepted and reordered pictures before one EndOfStream.
  ///
  /// Read remaining packets, then one EndOfStream. Held output can delay the drain until capacity is released.
  /// An empty stream can end without a format event. Further submissions return InvalidState while draining or
  /// ended. The session remains open for Reset().
  /// @return Success when the drain is requested, already pending, or complete. InvalidState during startup or
  /// reset, the recorded operational error after fatal failure, or Closed after retirement or on a moved-from handle.
  /// @see VideoEncodeOutput, TryRead()
  CodecResult<void> Finish();

  /// @brief Discards pending input and output and schedules a fresh stream with the same configuration.
  ///
  /// Discard takes effect on acceptance, including during a drain. Returned packets retain storage and reservations
  /// in the same output pool. TrySubmit() returns WouldBlock until platform recreation finishes; TryRead() returns
  /// no stale events. The new stream starts with a random-access picture and can use a different starting PTS.
  /// Use Create() to change the input format, encoding controls, or queue limits.
  /// @return Success when reset is accepted or already pending. InvalidState during startup or after a fatal
  /// error. Closed after retirement or on a moved-from handle.
  /// @see Create(), VideoEncoderConfig
  CodecResult<void> Reset();

  /// @brief Immediately retires the session and schedules asynchronous teardown.
  ///
  /// Safe to repeat or call from wakeup. Retirement ends further input, reads, and wakeup admission. A wakeup
  /// admitted before retirement may still run after return. Use cleanup_completed to observe platform release and
  /// callback quiescence before retiring state used by wakeup. Retained packet bytes do not delay completion.
  /// Allow the final callback to return and fence all codec work before unloading the module or terminating its worker.
  /// @see VideoEncoderConfig::cleanup_completed
  void Close() noexcept;

private:
  explicit VideoEncoder(std::shared_ptr<detail::VideoEncoderState> state);
  std::shared_ptr<detail::VideoEncoderState> state_;
};

/// @brief Creates a HuxerUI texture containing one platform video frame.
///
/// The texture remains usable after the input frame is released and the decoder is reset or closed.
/// macOS, iOS, Android, and Windows textures contain the full coded image. Use the frame's format to crop or rotate it
/// for display. Web textures preserve the browser frame's visible rectangle and use its display dimensions as the
/// texture's intrinsic size. The browser frame can include allocation padding beyond the configured coded dimensions.
/// Use the VideoFrame for the media timestamp and any additional presentation metadata.
///
/// Include the SDK platform texture header to use the concrete macos::PixelBufferTexture,
/// ios::PixelBufferTexture, android::GlTexture, windows::D3D11Texture, or web::VideoFrameTexture type.
/// Apple and Web textures retain the source image and its decoder output credit. Android and Windows create a GPU
/// snapshot in RGBA8 and BGRA8 respectively. Keep the texture alive through GPU use and treat the acquired pixels
/// as read-only. Create, use, and release Web textures on the browser main thread.
///
/// @param frame Valid eight-bit SDR frame with VideoStorage::Platform. Producer writes must have completed.
/// @return A texture with its frame published and further publication closed. InvalidArgument reports
/// an invalid or CPU frame. Unsupported reports an unavailable backend or unsupported platform image.
CodecResult<std::shared_ptr<ExternalTexture>> MakeExternalTexture(const VideoFrame& frame);

/// @brief Physical output size and framing for a display-oriented video texture.
struct VideoTextureOptions {
  /// Positive output width in pixels, up to 8192 and subject to the backend limit.
  std::uint32_t width = 0;
  /// Positive output height in pixels, up to 8192 and subject to the backend limit.
  std::uint32_t height = 0;
  /// Contain centers the entire image over opaque black. Cover center-crops the image to fill the texture.
  ImageFit fit = ImageFit::Contain;
};

/// @brief Creates an immutable texture with the requested physical dimensions.
///
/// Synchronously fits the frame's visible rectangle after applying pixel aspect ratio and display rotation.
/// Matching platform images can be retained directly, including their decoder output reservation. The texture
/// survives release of the input frame and decoder reset or close. Keep timing separately using frame.pts.
/// Create, use, and release Web frames and textures on the browser main thread.
/// @param frame Valid eight-bit SDR image with I420 or NV12 CPU planes or supported platform storage.
/// @param options Target pixel dimensions and either ImageFit::Contain or ImageFit::Cover.
/// @return The finished texture, InvalidArgument for invalid frame metadata or options, or Unsupported for an
/// unsupported layout, color space, or platform image.
CodecResult<std::shared_ptr<ExternalTexture>> MakeExternalTexture(const VideoFrame& frame, VideoTextureOptions options);

/// @brief Retains one published SDK texture image as a platform VideoFrame.
///
/// Complete producer writes according to the SDK texture's publication contract. Serialize publication and acquisition
/// to associate the intended image with its PTS. Later publications do not replace the returned frame. It retains the
/// acquired image and texture ownership, including any attached decoder reservation. Keep the retained pixels immutable.
/// Use the same frame for retries when VideoEncoder::TrySubmit() returns WouldBlock.
///
/// Supports SDR NV12 from macos::PixelBufferTexture, ios::PixelBufferTexture, and windows::D3D11Texture. Windows
/// synchronously converts an opaque BGRA8 snapshot to NV12 on the encoder's graphics adapter and requires even
/// dimensions. SDR Opaque is supported from android::GlTexture and web::VideoFrameTexture. On Web, acquire and
/// release the frame on the browser main thread.
/// @param texture Shared owner of an SDK texture with a completed publication.
/// @param format Pixel geometry, layout, and color metadata for the image. Use physical pixels, independent of the
/// texture's logical size. For Web, describe the visible image, excluding browser allocation padding.
/// @param pts Presentation time on the media timeline, with a positive timescale.
/// @param duration Optional positive presentation duration with a positive timescale.
/// @return A retained frame with empty CPU planes. InvalidState indicates that the texture has not published a frame.
/// InvalidArgument reports missing or inconsistent input. Unsupported reports an unavailable texture type or layout.
/// ResourceExhausted reports allocation failure or a Windows snapshot that remained busy during acquisition.
/// @see MakeExternalTexture(), VideoEncoder::TrySubmit(), VideoEncoderConfig::input_storage
CodecResult<VideoFrame> MakeVideoFrame(std::shared_ptr<const ExternalTexture> texture, VideoFormat format,
    MediaTimestamp pts, std::optional<MediaTimestamp> duration = std::nullopt);

} // namespace huxerui::media
