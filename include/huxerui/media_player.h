#pragma once

/// @file
/// @brief Platform audio/video playback, disk caching/prefetching, observable status, texture output, and VideoSurface
/// for HuxerUI.
///
/// Include <huxerui/media_player.h> and link HuxerUI::Media. Register Install() through the application's
/// application hooks before creating sessions with MediaPlayer::Create() or UseMediaPlayer().
/// Create an explicit MediaCache bucket with MediaCache::Open(), attach it to MediaPlayerOptions::cache, and call
/// MediaCache::Prefetch() to warm upcoming HTTP(S) progressive or HLS media on disk.
/// Video output renders through HuxerUI's ExternalTexture pipeline so VideoSurface stays frame-locked with HuxerUI
/// animations, clipping, and scrolling, remains transparent before the first frame, and supports multiple views
/// sharing a single MediaPlayer session.

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <huxerui/app.h>
#include <huxerui/external_texture.h>
#include <huxerui/file.h>
#include <huxerui/geometry.h>
#include <huxerui/lifecycle.h>
#include <huxerui/paint.h>
#include <huxerui/view.h>

namespace huxerui::media {

namespace detail {
struct InternalAccess;
} // namespace detail

/// @brief A media timeline position or duration expressed in double-precision seconds.
///
/// Fractional seconds are supported. Use count() to obtain seconds for display; this is not a wall-clock timestamp.
using MediaTime = std::chrono::duration<double>;

/// @brief An HTTP or HTTPS media location with optional request headers, cache key, and MIME type hint.
///
/// Networking, redirects, and decoding are handled by the platform media backend or the attached MediaCache proxy.
/// Applications remain responsible for network permissions, transport-security policy, and browser CORS rules.
struct MediaHttpSource {
  /// Absolute HTTP or HTTPS URL with a nonempty authority; validated when wrapped in MediaSource.
  std::string url;
  /// Optional HTTP request headers. Names must be nonempty HTTP tokens; values must not contain NUL, CR, or LF.
  /// Supported on Android, iOS, macOS, and (when routed through MediaCache) Windows and Linux. Browser media elements
  /// cannot attach arbitrary custom headers and report MediaErrorCode::Unsupported when nonempty.
  std::map<std::string, std::string, std::less<>> headers;
  /// Optional stable cache key used by MediaCache instead of url. Useful when CDN URLs contain expiring auth tokens.
  /// Must not contain NUL, CR, or LF characters.
  std::string cache_key;
  /// Optional MIME type hint such as "application/x-mpegURL", "application/dash+xml", or "video/mp4".
  /// Useful for extensionless CDN URLs so platform demuxers select the right stream handler immediately.
  /// Must not contain NUL, CR, or LF characters.
  std::string mime_type;

  bool operator==(const MediaHttpSource&) const = default;
};

/// @brief A retained local file, picker-granted file reference, or HTTP(S) media input.
///
/// The loaded source is retained while the backend uses it. FileReference preserves the original access capability;
/// use it for picker results and browser files rather than extracting a path and losing permissions.
/// Wrapping an HTTP source validates its URL, header syntax, cache_key, and mime_type and throws std::invalid_argument
/// on malformed input. Asynchronous loading errors are reported via MediaPlayer::SubscribeError() / OnError().
class MediaSource final {
public:
  /// @brief Retains a local file path for playback without opening or inspecting its contents.
  /// @param file Local file value copied or moved into the source.
  explicit MediaSource(File file);

  /// @brief Retains a file reference and its access capability for playback.
  /// @param reference File reference copied or moved into the source; platform loading checks readability.
  explicit MediaSource(FileReference reference);

  /// @brief Validates and retains an HTTP or HTTPS source without starting a network request.
  /// @param source Absolute URL and optional headers, cache key, and MIME hint copied or moved into the source.
  /// @throws std::invalid_argument If the URL, headers, cache_key, or mime_type violate MediaHttpSource requirements.
  explicit MediaSource(MediaHttpSource source);

private:
  std::variant<File, FileReference, MediaHttpSource> value_;
  friend struct detail::InternalAccess;
};

/// @brief The published playback lifecycle phase, distinct from buffering, seeking, and first-frame flags.
enum class MediaPlaybackPhase {
  /// No source is prepared; this is the initial phase and the phase after Clear() or Close().
  Empty,
  /// The current source is being prepared. Play() may record intent to start once Ready.
  Preparing,
  /// The source is prepared and ready to start playback; this does not imply playback has started.
  Ready,
  /// The backend reports active playback. Inspect MediaPlayerStatus::is_buffering separately for stalls.
  Playing,
  /// The backend reports a pause, or playback was denied by platform policy.
  Paused,
  /// A platform interruption prevented intended playback; resumption remains subject to platform policy.
  Interrupted,
  /// Natural completion of the current source. Successful looping does not enter this phase.
  Ended,
  /// A fatal error stopped the current source. Prepare() can retry or replace it; Clear() resets to Empty.
  Failed
};

/// @brief Whether the current source accepts timeline seeks according to the backend.
enum class MediaSeekability {
  /// The backend has not yet established seekability; SeekTo() is rejected until known.
  Unknown,
  /// The backend reports that this source cannot seek.
  NotSeekable,
  /// The backend reports that this source supports seeking.
  Seekable
};

/// @brief Buffering strategy for a MediaPlayer session.
enum class MediaBufferProfile {
  /// Balanced buffering defaults suited for general audio and long-form video playback.
  Default,
  /// Low-latency start thresholds suited for short-video and vertical feed players that prioritize quick first frames.
  FastStart
};

/// @brief System audio-focus and audio-session participation policy for a MediaPlayer session.
enum class MediaAudioPolicy {
  /// Requests exclusive system audio focus only when actively playing with audible output (!muted && volume > 0).
  /// Prewarming, paused, and muted sessions do not interrupt other audio.
  ExclusiveWhenAudible,
  /// Plays audio while allowing mixing with other audio sessions where supported by the platform.
  Mix,
  /// Never requests system audio focus; suited for silent previews or externally coordinated audio routing.
  NeverFocus
};

/// @brief Accuracy preference for timeline seek operations.
enum class MediaSeekMode {
  /// Platform default seek behavior.
  Default,
  /// Prefer the nearest sync/keyframe for responsive interactive scrubbing.
  Fast,
  /// Request frame-accurate positioning where supported by the backend.
  Exact
};

/// @brief Portable categories for asynchronous media failures.
///
/// Inspect MediaError::fatal to decide whether the current source failed permanently or reported a recoverable issue.
enum class MediaErrorCode {
  /// The requested media location could not be found.
  NotFound,
  /// Access to the source was denied.
  PermissionDenied,
  /// The backend could not use the supplied media source.
  InvalidSource,
  /// The requested source, format, header, or capability is unsupported by the active platform adapter.
  Unsupported,
  /// A network operation required to load, prefetch, or stream the source failed.
  Network,
  /// Media container parsing or codec decoding failed.
  Decode,
  /// An audio or video output operation failed.
  Output,
  /// Platform playback policy denied playback, such as browser autoplay user-gesture restrictions.
  PlaybackNotAllowed,
  /// A requested seek, including a loop restart, failed.
  SeekFailed,
  /// The backend error could not be mapped to a more specific category.
  Unknown
};

/// @brief A buffered interval on the media timeline, expressed in seconds.
///
/// Endpoints reflect backend-reported availability rather than exact frame boundaries.
struct MediaTimeRange {
  /// Beginning of the interval relative to the media timeline origin.
  MediaTime start{};
  /// End position of the interval; end is always greater than or equal to start.
  MediaTime end{};

  bool operator==(const MediaTimeRange&) const = default;
};

/// @brief High-frequency playback clock and buffer snapshot, kept separate from MediaPlayerStatus.
///
/// Query via MediaPlayer::Progress() or MediaPlayer::EstimatedPosition(), or observe via
/// MediaPlayer::SubscribeProgress() / MediaPlayer::OnProgress(). Backend progress polling runs only while actively
/// playing, preparing, or buffering so paused and prewarmed sessions incur no idle polling overhead.
struct MediaPlaybackProgress {
  /// Last published playback position from the backend. SeekTo() does not optimistically overwrite this field.
  MediaTime position{};
  /// Finite media duration when known; missing for unknown or live streams.
  std::optional<MediaTime> duration;
  /// Backend-reported buffered intervals when available.
  std::optional<std::vector<MediaTimeRange>> buffered_ranges;
  /// Monotonic host clock timestamp recorded when position was sampled; used by MediaPlayer::EstimatedPosition().
  std::chrono::steady_clock::time_point sampled_at{};

  bool operator==(const MediaPlaybackProgress&) const = default;
};

/// @brief A media failure with a portable category and optional platform diagnostic details.
struct MediaError {
  /// Portable category suitable for application recovery logic.
  MediaErrorCode code = MediaErrorCode::Unknown;
  /// Human-readable diagnostic text; do not parse as a stable machine identifier.
  std::string message;
  /// Backend-specific diagnostic code as text, or empty when unavailable.
  std::string platform_code;
  /// True when the active source entered MediaPlaybackPhase::Failed and this error is retained in Status().error.
  /// False for recoverable notifications delivered only through error callbacks.
  bool fatal = false;

  bool operator==(const MediaError&) const = default;
};

/// @brief Configuration for opening a disk-backed MediaCache bucket.
struct MediaCacheConfig {
  /// UTF-8 cache directory path. When empty, the library chooses a platform-appropriate temporary cache subdirectory.
  std::string directory;
  /// Maximum on-disk byte budget enforced by least-recently-used eviction. Must be strictly positive.
  std::uint64_t max_bytes = 256ull * 1024ull * 1024ull;

  bool operator==(const MediaCacheConfig&) const = default;
};

/// @brief Options controlling a single MediaCache::Prefetch() operation.
struct MediaPrefetchOptions {
  /// Maximum number of media bytes to fetch into the cache for this request. Must be strictly positive.
  /// For progressive media this bounds the prefetched leading byte prefix; for HLS it bounds the leading segments.
  std::uint64_t max_bytes = 1024ull * 1024ull;

  bool operator==(const MediaPrefetchOptions&) const = default;
};

/// @brief Progress snapshot reported during an active MediaCache::Prefetch() operation.
struct MediaPrefetchProgress {
  /// Number of bytes currently written to or already present in the cache for this request.
  std::uint64_t cached_bytes = 0;
  /// Total expected byte count for the requested prefetch budget when known.
  std::optional<std::uint64_t> total_bytes;

  bool operator==(const MediaPrefetchProgress&) const = default;
};

/// @brief Handle to a launched MediaCache::Prefetch() operation.
///
/// Copying a handle shares control of the same underlying prefetch request. Destroying a handle does not cancel
/// an in-flight prefetch; call Cancel() explicitly when a scheduled prefetch is no longer needed.
class MediaPrefetchTask final {
public:
  MediaPrefetchTask() noexcept = default;
  MediaPrefetchTask(const MediaPrefetchTask&) noexcept = default;
  MediaPrefetchTask(MediaPrefetchTask&&) noexcept = default;
  MediaPrefetchTask& operator=(const MediaPrefetchTask&) noexcept = default;
  MediaPrefetchTask& operator=(MediaPrefetchTask&&) noexcept = default;
  ~MediaPrefetchTask() = default;

  /// @brief Requests cooperative cancellation of this prefetch task.
  ///
  /// Repeated calls and calls on an empty or finished handle are safe no-ops.
  void Cancel() const noexcept;

  /// @brief Reports whether this prefetch task is still running.
  /// @return True while the request has not completed or been canceled; false otherwise.
  bool IsActive() const noexcept;

  bool operator==(const MediaPrefetchTask&) const = default;

private:
  class Impl;

  explicit MediaPrefetchTask(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
  friend struct detail::InternalAccess;
};

/// @brief Handle to an explicit, shareable disk cache bucket for HTTP(S) media playback and prefetching.
///
/// Separate MediaCache instances with distinct directories maintain independent storage quotas and eviction domains.
/// Pass an open MediaCache into MediaPlayerOptions::cache so playback reuses prefetched and previously streamed bytes.
/// @see MediaPlayerOptions, MediaPlayer::Prepare()
class MediaCache final {
public:
  MediaCache() noexcept = default;
  MediaCache(const MediaCache&) noexcept = default;
  MediaCache(MediaCache&&) noexcept = default;
  MediaCache& operator=(const MediaCache&) noexcept = default;
  MediaCache& operator=(MediaCache&&) noexcept = default;
  ~MediaCache() = default;

  /// @brief Opens or attaches to the disk cache bucket described by config.
  /// @param config Cache directory and LRU byte budget; max_bytes must be strictly positive.
  /// @return A valid MediaCache handle sharing the configured cache directory.
  /// @throws std::invalid_argument If config.max_bytes is zero.
  /// @throws std::runtime_error If the cache directory cannot be created or opened.
  static MediaCache Open(MediaCacheConfig config = {});

  /// @brief Reports whether this handle references an open cache instance.
  /// @return True if opened via MediaCache::Open(); false for a default-constructed handle.
  bool IsValid() const noexcept;

  /// @brief Returns the effective configuration of this cache bucket, including the resolved directory path.
  /// @return The resolved MediaCacheConfig, or a default config when invalid.
  MediaCacheConfig Config() const;

  /// @brief Asynchronously prefetches leading bytes or HLS segments of an HTTP(S) source into this cache.
  ///
  /// Non-HTTP sources and unsupported platforms (such as Web) complete with a MediaErrorCode::Unsupported error via
  /// on_complete. Callbacks may run on a background worker thread unless synchronized by the caller.
  /// @param source HTTP(S) MediaSource to prefetch; headers, cache_key, and mime_type are honored.
  /// @param options Prefetch byte budget; max_bytes must be strictly positive.
  /// @param on_progress Optional progress callback invoked as cached bytes advance.
  /// @param on_complete Optional completion callback receiving std::nullopt on success or a MediaError on failure.
  /// @return A handle that can cancel or inspect the running prefetch task.
  /// @throws std::invalid_argument If options.max_bytes is zero.
  /// @throws std::logic_error If this MediaCache handle is invalid.
  MediaPrefetchTask Prefetch(const MediaSource& source, MediaPrefetchOptions options = {},
                             std::function<void(const MediaPrefetchProgress&)> on_progress = {},
                             std::function<void(std::optional<MediaError>)> on_complete = {}) const;

  /// @brief Removes all cached entries associated with cache_key from this bucket.
  /// @param cache_key Logical cache key (MediaHttpSource::cache_key or the normalized URL when cache_key was empty).
  void Evict(std::string_view cache_key) const;

  /// @brief Removes all cached media data stored in this cache bucket.
  void Clear() const;

  /// @brief Returns the approximate number of bytes currently stored in this cache bucket.
  /// @return Stored byte count, or zero for an invalid handle.
  std::uint64_t UsageBytes() const;

  bool operator==(const MediaCache&) const = default;

private:
  class Impl;

  explicit MediaCache(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
  friend struct detail::InternalAccess;
};

/// @brief Configuration applied when creating a MediaPlayer session.
struct MediaPlayerOptions {
  /// Buffering profile controlling startup latency versus steady-state buffer depth.
  MediaBufferProfile buffer_profile = MediaBufferProfile::Default;
  /// Initial system audio-focus policy; can also be adjusted dynamically via MediaPlayer::SetAudioPolicy().
  MediaAudioPolicy audio_policy = MediaAudioPolicy::ExclusiveWhenAudible;
  /// Optional disk cache bucket shared with MediaCache::Prefetch() for HTTP(S) sources.
  std::optional<MediaCache> cache;

  bool operator==(const MediaPlayerOptions&) const = default;
};

/// @brief Per-source preparation options supplied to MediaPlayer::Prepare().
struct MediaPrepareOptions {
  /// Optional initial timeline position to seek to before starting playback. Must be finite and nonnegative.
  MediaTime start_position{};
  /// Whether to read and populate the MediaCache attached to MediaPlayerOptions::cache for this HTTP(S) source.
  bool use_cache = true;

  bool operator==(const MediaPrepareOptions&) const = default;
};

/// @brief Low-frequency value snapshot of a MediaPlayer session's lifecycle, metadata, and preferences.
///
/// Intentionally excludes rapidly changing playback position and buffered intervals so UI scopes observing Status()
/// do not recompose on every clock tick. Obtain via MediaPlayer::Status() or MediaPlayer::SubscribeStatus().
struct MediaPlayerStatus {
  /// Current published playback lifecycle phase.
  MediaPlaybackPhase phase = MediaPlaybackPhase::Empty;
  /// Current source's reported seek capability.
  MediaSeekability seekability = MediaSeekability::Unknown;
  /// Requested playback intent; may remain true while preparing, buffering, or interrupted.
  bool play_when_ready = false;
  /// Whether the backend currently reports active buffering or stalling.
  bool is_buffering = false;
  /// Whether a seek or loop restart is currently pending completion.
  bool is_seeking = false;
  /// True once the first video frame of the current source has been published to VideoTexture().
  /// Resets to false on every Prepare(), Clear(), or Close().
  bool first_frame_rendered = false;
  /// Finite media duration when known.
  std::optional<MediaTime> duration;
  /// Whether the backend reports an audio track; missing until track metadata is known.
  std::optional<bool> has_audio;
  /// Whether the backend reports a video track; missing until track metadata is known.
  std::optional<bool> has_video;
  /// Backend-reported display video dimensions when known (accounting for pixel aspect ratio and rotation).
  std::optional<Size> video_size;
  /// Requested normalized volume in [0, 1]; preserved across Prepare() and Clear().
  double volume = 1.0;
  /// Requested mute preference; preserved across Prepare() and Clear().
  bool muted = false;
  /// Requested loop preference; preserved across Prepare() and Clear().
  bool looping = false;
  /// Requested playback speed multiplier in (0, 4.0]; preserved across Prepare() and Clear().
  double playback_rate = 1.0;
  /// Active system audio-focus policy; preserved across Prepare() and Clear().
  MediaAudioPolicy audio_policy = MediaAudioPolicy::ExclusiveWhenAudible;
  /// Retained fatal error for the current source; reset by Prepare(), Clear(), or Close().
  std::optional<MediaError> error;

  bool operator==(const MediaPlayerStatus&) const = default;
};

/// @brief Move-only RAII subscription token returned by MediaPlayer imperative subscription methods.
///
/// Destroying a MediaSubscription automatically unregisters its callback on the owning UI thread. Retain the returned
/// token for as long as notifications are desired, or call Cancel() to unsubscribe earlier.
class MediaSubscription final {
public:
  MediaSubscription() noexcept = default;
  MediaSubscription(const MediaSubscription&) = delete;
  MediaSubscription& operator=(const MediaSubscription&) = delete;

  MediaSubscription(MediaSubscription&& other) noexcept : cancel_(std::exchange(other.cancel_, {})) {}

  MediaSubscription& operator=(MediaSubscription&& other) noexcept {
    if (this != &other) {
      Cancel();
      cancel_ = std::exchange(other.cancel_, {});
    }
    return *this;
  }

  ~MediaSubscription() { Cancel(); }

  /// @brief Unregisters this subscription immediately; repeated calls are safe no-ops.
  void Cancel() noexcept {
    if (auto cancel = std::exchange(cancel_, {})) {
      cancel();
    }
  }

  /// @brief Reports whether this handle still holds an active subscription.
  /// @return True if Cancel() has not been called on an active subscription; false otherwise.
  bool IsActive() const noexcept { return static_cast<bool>(cancel_); }

private:
  explicit MediaSubscription(std::function<void()> cancel) noexcept : cancel_(std::move(cancel)) {}

  std::function<void()> cancel_;
  friend class MediaPlayer;
};

/// @brief A first-class UI-thread handle to an audio/video playback session.
///
/// Sessions can be created imperatively outside composition via MediaPlayer::Create() (for player pools, cross-route
/// handoff, or headless controllers) or bound to a composable scope via UseMediaPlayer(). Copying a handle shares the
/// same underlying session; destroying the final handle or calling Close() releases the platform player engine.
///
/// All methods except IsOpen() and Close() enforce UI-thread affinity and throw std::logic_error if called from
/// another thread. Command bool results report acceptance rather than asynchronous platform completion.
/// @see UseMediaPlayer(), VideoSurface(), MediaCache
class MediaPlayer final {
public:
  MediaPlayer() noexcept = default;
  MediaPlayer(const MediaPlayer&) noexcept = default;
  MediaPlayer(MediaPlayer&&) noexcept = default;
  MediaPlayer& operator=(const MediaPlayer&) noexcept = default;
  MediaPlayer& operator=(MediaPlayer&&) noexcept = default;
  ~MediaPlayer() = default;

  /// @brief Creates an independent media player session outside composition.
  ///
  /// Register huxerui::media::Install() in AppOptions::application_hooks before calling. Must be invoked on the UI
  /// thread outside active composition (for example from Lifecycle setup, event handlers, or a headless controller).
  /// @param options Initial buffering profile, audio-focus policy, and optional MediaCache bucket.
  /// @return An open MediaPlayer handle whose underlying engine stays alive until Close() or final handle destruction.
  /// @throws std::logic_error If called during active composition or before Install() has initialized the runtime.
  static MediaPlayer Create(MediaPlayerOptions options = {});

  /// @brief Reports whether this handle references an open, connected platform player session.
  /// @return True while open and attached to its backend; false for an empty handle or after Close().
  bool IsOpen() const noexcept;

  /// @brief Permanently releases the underlying platform player engine and resets the session to Empty.
  ///
  /// Safe to call multiple times or on an empty handle. Subsequent commands on any handle to this session return false.
  void Close() const noexcept;

  /// @brief Reads the latest low-frequency session status snapshot.
  ///
  /// Calling during HuxerUI composition subscribes that scope only to MediaPlayerStatus changes (not high-frequency
  /// playback position updates). Outside composition this is an ordinary point-in-time read on the owning UI thread.
  /// @return A value copy of the current MediaPlayerStatus.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  MediaPlayerStatus Status() const;

  /// @brief Reads the latest backend-sampled playback progress without subscribing the calling composition scope.
  /// @return The most recent MediaPlaybackProgress snapshot.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  MediaPlaybackProgress Progress() const;

  /// @brief Computes a smooth current playback position using monotonic clock extrapolation while Playing.
  ///
  /// When actively playing without buffering or seeking, advances the last sampled position by elapsed host time
  /// scaled by playback_rate and clamped to any known duration. Otherwise returns Progress().position.
  /// @return Estimated current playback position on the media timeline.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  MediaTime EstimatedPosition() const;

  /// @brief Returns the observable ExternalTexture carrying the current source's video frames.
  ///
  /// Returns an empty pointer when no source is prepared, for audio-only media, or before the current source renders
  /// its first frame, preventing stale frames from a previous source from flashing during rapid switching.
  /// Calling during composition subscribes that scope only when the texture identity changes, never per video frame.
  /// @return Shared pointer to the active ExternalTexture, or nullptr if no video frame is ready yet.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  std::shared_ptr<ExternalTexture> VideoTexture() const;

  /// @brief Prepares a new source and decodes its first frame without auto-playing, reusing the underlying engine.
  ///
  /// Cancels pending seeks and playback intent, invalidates callbacks from the prior source, resets
  /// first_frame_rendered to false, hides the previous source's VideoTexture(), and enters Preparing.
  /// Volume, mute, looping, playback_rate, and audio_policy preferences are preserved.
  /// @param source Media input retained until replaced, cleared, or closed.
  /// @param options Optional initial start_position and cache usage control.
  /// @return True if accepted by an open session; false if closed or empty.
  /// @throws std::invalid_argument If options.start_position is negative or nonfinite.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool Prepare(MediaSource source, MediaPrepareOptions options = {}) const;

  /// @brief Releases the active source and returns to Empty while keeping the underlying engine warm for reuse.
  ///
  /// Clears retained errors, video texture visibility, and playback intent while preserving volume, mute, looping,
  /// playback_rate, and audio_policy preferences. Does not emit Ended notifications.
  /// @return True if open; false if closed or empty.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool Clear() const;

  /// @brief Requests playback or records playback intent while the current source is Preparing.
  ///
  /// Repeated calls are idempotent. From Ended, restarts from the beginning when the source is finite and seekable.
  /// @return True if accepted; false if closed, Empty, Failed, or unable to replay an Ended source.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool Play() const;

  /// @brief Cancels playback intent and requests a pause without clearing the source or position.
  /// @return True if accepted or already paused in intent; false if closed, Empty, or Failed.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool Pause() const;

  /// @brief Requests a timeline seek on a prepared, seekable source.
  ///
  /// At most one platform seek is in flight at a time; newer targets coalesce and replace pending requests.
  /// @param position Finite, nonnegative target seconds; clamped to duration when known.
  /// @param mode Accuracy preference (Default, Fast nearest keyframe, or Exact).
  /// @return True if accepted; false if closed, Preparing, Failed, or not known to be seekable.
  /// @throws std::invalid_argument If position is negative or nonfinite.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SeekTo(MediaTime position, MediaSeekMode mode = MediaSeekMode::Default) const;

  /// @brief Sets the playback speed multiplier, preserved across Prepare() and Clear().
  ///
  /// Changing the rate while paused does not start playback. Backends without rate control report a nonfatal
  /// MediaErrorCode::Unsupported error via error callbacks.
  /// @param rate Finite playback speed multiplier in the range (0, 4.0].
  /// @return True if open and accepted; false if closed or empty.
  /// @throws std::invalid_argument If rate is nonfinite, <= 0, or > 4.0.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SetPlaybackRate(double rate) const;

  /// @brief Sets the normalized output volume without modifying the mute flag.
  /// @param volume Finite normalized volume in [0, 1].
  /// @return True if open and accepted; false if closed or empty.
  /// @throws std::invalid_argument If volume is nonfinite or outside [0, 1].
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SetVolume(double volume) const;

  /// @brief Sets output muting without altering the stored volume level.
  /// @param muted True to silence output; false to restore output at the stored volume.
  /// @return True if open and accepted; false if closed or empty.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SetMuted(bool muted) const;

  /// @brief Sets automatic replay on natural completion, preserved across Prepare() and Clear().
  /// @param looping True to restart automatically at completion on finite seekable sources; false to stop at Ended.
  /// @return True if open and accepted; false if closed or empty.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SetLooping(bool looping) const;

  /// @brief Updates the system audio-focus participation policy dynamically.
  /// @param policy Desired audio-focus policy (ExclusiveWhenAudible, Mix, or NeverFocus).
  /// @return True if open and accepted; false if closed or empty.
  /// @throws std::logic_error If called from a thread other than the owning UI thread.
  bool SetAudioPolicy(MediaAudioPolicy policy) const;

  /// @brief Imperatively subscribes to low-frequency MediaPlayerStatus transitions outside or inside composition.
  ///
  /// Delivers the current status asynchronously once upon registration when open, then on subsequent changes.
  /// Retain the returned MediaSubscription; destroying it unsubscribes automatically.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @return RAII subscription token that cancels this listener when destroyed.
  /// @throws std::invalid_argument If handler is empty.
  /// @throws std::logic_error If called from another thread or on an empty handle.
  MediaSubscription SubscribeStatus(std::function<void(const MediaPlayerStatus&)> handler) const;

  /// @brief Imperatively subscribes to playback progress updates.
  ///
  /// Delivers an initial progress snapshot when open, then updates while playing, preparing, buffering, or on
  /// lifecycle transitions such as seek completion and pause.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @return RAII subscription token that cancels this listener when destroyed.
  /// @throws std::invalid_argument If handler is empty.
  /// @throws std::logic_error If called from another thread or on an empty handle.
  MediaSubscription SubscribeProgress(std::function<void(const MediaPlaybackProgress&)> handler) const;

  /// @brief Imperatively subscribes to first-frame-rendered events (at most once per Prepare() generation).
  ///
  /// Ideal for hiding a cover poster image at the exact frame VideoTexture() becomes visible.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @return RAII subscription token that cancels this listener when destroyed.
  /// @throws std::invalid_argument If handler is empty.
  /// @throws std::logic_error If called from another thread or on an empty handle.
  MediaSubscription SubscribeFirstFrame(std::function<void()> handler) const;

  /// @brief Imperatively subscribes to natural source completion (excluding loops, Clear(), and fatal errors).
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @return RAII subscription token that cancels this listener when destroyed.
  /// @throws std::invalid_argument If handler is empty.
  /// @throws std::logic_error If called from another thread or on an empty handle.
  MediaSubscription SubscribeEnded(std::function<void()> handler) const;

  /// @brief Imperatively subscribes to fatal and recoverable playback errors without replaying historical failures.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @return RAII subscription token that cancels this listener when destroyed.
  /// @throws std::invalid_argument If handler is empty.
  /// @throws std::logic_error If called from another thread or on an empty handle.
  MediaSubscription SubscribeError(std::function<void(const MediaError&)> handler) const;

  /// @brief Declaratively subscribes to MediaPlayerStatus updates for the owning composition lifetime.
  /// @tparam Dependencies Values or observable State handles controlling subscription refresh.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @param dependencies Optional Lifecycle dependency list.
  /// @pre Call during active HuxerUI composition.
  /// @throws std::invalid_argument If handler is empty.
  template <class... Dependencies>
  void OnStatus(std::function<void(const MediaPlayerStatus&)> handler, Dependencies&&... dependencies) const {
    if (!handler) {
      throw std::invalid_argument("HuxerUI media status handler must not be empty");
    }
    Lifecycle(
        [player = *this, handler = std::move(handler)] {
          auto subscription = std::make_shared<MediaSubscription>(player.SubscribeStatus(handler));
          return [subscription] { subscription->Cancel(); };
        },
        *this, std::forward<Dependencies>(dependencies)...);
  }

  /// @brief Declaratively subscribes to playback progress updates for the owning composition lifetime.
  /// @tparam Dependencies Values or observable State handles controlling subscription refresh.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @param dependencies Optional Lifecycle dependency list.
  /// @pre Call during active HuxerUI composition.
  /// @throws std::invalid_argument If handler is empty.
  template <class... Dependencies>
  void OnProgress(std::function<void(const MediaPlaybackProgress&)> handler, Dependencies&&... dependencies) const {
    if (!handler) {
      throw std::invalid_argument("HuxerUI media progress handler must not be empty");
    }
    Lifecycle(
        [player = *this, handler = std::move(handler)] {
          auto subscription = std::make_shared<MediaSubscription>(player.SubscribeProgress(handler));
          return [subscription] { subscription->Cancel(); };
        },
        *this, std::forward<Dependencies>(dependencies)...);
  }

  /// @brief Declaratively subscribes to first-frame-rendered notifications for the owning composition lifetime.
  /// @tparam Dependencies Values or observable State handles controlling subscription refresh.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @param dependencies Optional Lifecycle dependency list.
  /// @pre Call during active HuxerUI composition.
  /// @throws std::invalid_argument If handler is empty.
  template <class... Dependencies>
  void OnFirstFrame(std::function<void()> handler, Dependencies&&... dependencies) const {
    if (!handler) {
      throw std::invalid_argument("HuxerUI media first-frame handler must not be empty");
    }
    Lifecycle(
        [player = *this, handler = std::move(handler)] {
          auto subscription = std::make_shared<MediaSubscription>(player.SubscribeFirstFrame(handler));
          return [subscription] { subscription->Cancel(); };
        },
        *this, std::forward<Dependencies>(dependencies)...);
  }

  /// @brief Declaratively subscribes to natural source completion for the owning composition lifetime.
  /// @tparam Dependencies Values or observable State handles controlling subscription refresh.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @param dependencies Optional Lifecycle dependency list.
  /// @pre Call during active HuxerUI composition.
  /// @throws std::invalid_argument If handler is empty.
  template <class... Dependencies>
  void OnEnded(std::function<void()> handler, Dependencies&&... dependencies) const {
    if (!handler) {
      throw std::invalid_argument("HuxerUI media ended handler must not be empty");
    }
    Lifecycle(
        [player = *this, handler = std::move(handler)] {
          auto subscription = std::make_shared<MediaSubscription>(player.SubscribeEnded(handler));
          return [subscription] { subscription->Cancel(); };
        },
        *this, std::forward<Dependencies>(dependencies)...);
  }

  /// @brief Declaratively subscribes to playback error notifications for the owning composition lifetime.
  /// @tparam Dependencies Values or observable State handles controlling subscription refresh.
  /// @param handler Nonempty callback invoked on the owning UI thread.
  /// @param dependencies Optional Lifecycle dependency list.
  /// @pre Call during active HuxerUI composition.
  /// @throws std::invalid_argument If handler is empty.
  template <class... Dependencies>
  void OnError(std::function<void(const MediaError&)> handler, Dependencies&&... dependencies) const {
    if (!handler) {
      throw std::invalid_argument("HuxerUI media error handler must not be empty");
    }
    Lifecycle(
        [player = *this, handler = std::move(handler)] {
          auto subscription = std::make_shared<MediaSubscription>(player.SubscribeError(handler));
          return [subscription] { subscription->Cancel(); };
        },
        *this, std::forward<Dependencies>(dependencies)...);
  }

  bool operator==(const MediaPlayer&) const = default;

private:
  class Impl;

  explicit MediaPlayer(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
  friend struct detail::InternalAccess;
};

/// @brief Declares a MediaPlayer session tied to the current HuxerUI composition scope.
///
/// Opens its platform backend during committed Lifecycle setup and closes it automatically when the owning scope
/// unmounts. For player pools, cross-route handoff, or headless controllers, use MediaPlayer::Create() instead.
/// @param options Initial buffering profile, audio-focus policy, and optional MediaCache bucket.
/// @pre Call during active HuxerUI composition after Install() has been registered.
/// @return A handle to the composition-owned MediaPlayer session.
MediaPlayer UseMediaPlayer(MediaPlayerOptions options = {});

/// @brief Video fitting and alignment within a bounded VideoSurface.
///
/// These properties affect presentation only, not decoding, playback position, or session ownership.
struct VideoSurfaceProperties {
  /// Contain fits the whole video, Cover fills with cropping, Fill stretches, None keeps natural size, and
  /// ScaleDown reduces only oversized content. Defaults to Contain.
  ImageFit fit = ImageFit::Contain;
  /// Horizontal content placement: Start, Center, or End. Stretch is invalid; defaults to Center.
  HorizontalAlignment horizontal_alignment = HorizontalAlignment::Center;
  /// Vertical content placement: Start, Center, or End. Stretch is invalid; defaults to Center.
  VerticalAlignment vertical_alignment = VerticalAlignment::Center;

  bool operator==(const VideoSurfaceProperties&) const = default;
};

/// @brief Declares a transparent, frame-locked video view rendering a MediaPlayer's ExternalTexture.
///
/// Supply bounded layout; the view draws nothing before the current source renders its first frame so poster images
/// or backgrounds placed underneath show through cleanly without black flashes. Multiple VideoSurface views may
/// render the same MediaPlayer simultaneously with independent layout, clipping, and fitting properties.
/// Removing a VideoSurface neither pauses playback nor releases the session.
/// @param player MediaPlayer whose VideoTexture() is displayed on the owning UI thread.
/// @param properties Fitting and alignment options; defaults to centered Contain.
/// @return A declarative HuxerUI View to place in the UI layout.
/// @throws std::invalid_argument If either alignment is Stretch.
View VideoSurface(MediaPlayer player, VideoSurfaceProperties properties = {});

/// @brief Registers Lib-Media's platform playback, caching, and photo-library integrations for an application.
///
/// Add this function once to AppOptions::application_hooks before creating MediaPlayer or MediaLibrary sessions.
/// @param context Application context receiving the library's platform registrations during startup.
void Install(ApplicationContext& context);

} // namespace huxerui::media
