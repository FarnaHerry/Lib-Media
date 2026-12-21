#include <huxerui/huxerui.h>
#include <huxerui/media_player.h>
#include <huxerui/media_library.h>
#include <app_resources.h>

#include "decoded_preview.h"

#include <algorithm>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>

using namespace huxerui;
using namespace huxerui::media;

namespace {

#if defined(__APPLE__) && TARGET_OS_IOS
constexpr bool photos_preview_supported = true;
#else
constexpr bool photos_preview_supported = false;
#endif

enum class PreviewSource { Movie, Audio, Photos, Sample };

constexpr const char* kSampleMp4Url = "https://media.w3.org/2010/05/sintel/trailer.mp4";
constexpr const char* kSampleMp4Key = "preview:sintel-mp4";
constexpr const char* kSampleHlsUrl =
    "https://devstreaming-cdn.apple.com/videos/streaming/examples/img_bipbop_adv_example_fmp4/master.m3u8";
constexpr const char* kSampleHlsKey = "preview:apple-hls";

std::string PresetCacheKey(const std::string& url) {
  if (url == kSampleMp4Url) {
    return kSampleMp4Key;
  }
  if (url == kSampleHlsUrl) {
    return kSampleHlsKey;
  }
  return {};
}

std::string PresetMimeType(const std::string& url) {
  if (url == kSampleMp4Url) {
    return "video/mp4";
  }
  if (url == kSampleHlsUrl) {
    return "application/x-mpegURL";
  }
  return {};
}

std::string ByteSizeLabel(std::uint64_t bytes) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(1);
  if (bytes >= 1024ull * 1024ull) {
    out << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
  } else if (bytes >= 1024ull) {
    out << (static_cast<double>(bytes) / 1024.0) << " KB";
  } else {
    out << bytes << " B";
  }
  return out.str();
}

std::string TimeLabel(MediaTime time) {
  const auto seconds = static_cast<long long>(std::max(0.0, time.count()));
  std::ostringstream text;
  if (seconds >= 3600) text << seconds / 3600 << ':' << std::setw(2) << std::setfill('0');
  text << (seconds >= 3600 ? seconds / 60 % 60 : seconds / 60)
       << ':' << std::setw(2) << std::setfill('0') << seconds % 60;
  return text.str();
}

const char* PhaseLabel(MediaPlaybackPhase phase) {
  switch (phase) {
    case MediaPlaybackPhase::Empty: return "Nothing loaded";
    case MediaPlaybackPhase::Preparing: return "Preparing";
    case MediaPlaybackPhase::Ready: return "Ready to play";
    case MediaPlaybackPhase::Playing: return "Playing";
    case MediaPlaybackPhase::Paused: return "Paused";
    case MediaPlaybackPhase::Interrupted: return "Interrupted";
    case MediaPlaybackPhase::Ended: return "Finished";
    case MediaPlaybackPhase::Failed: return "Playback failed";
  }
  return "Unknown";
}

[[huxerui::composable]]
View SecondaryAction(View content) {
  const auto& colors = UseTheme().colors;
  auto style = UseEnvironment<ButtonStyle>();
  style.normal.background = colors.surface_container_highest;
  style.normal.foreground = colors.on_surface;
  style.disabled.background = colors.surface_container;
  style.disabled.foreground = colors.on_surface_variant;
  ThemeDefinition overrides;
  overrides.Set(style);
  return Theme(overrides, content);
}

[[huxerui::composable]]
View TransportButton(ImageVariant icon, std::string label, bool enabled, bool primary,
    std::function<void()> action) {
  const auto& colors = UseTheme().colors;
  auto style = UseEnvironment<IconButtonStyle>();
  if (primary) {
    style.icon_size = 30.0F;
    style.minimum_interactive_size = 64.0F;
    style.state_layer_size = 64.0F;
    style.normal.corner_radii = CornerRadii(32.0F);
  }
  style.normal.background = primary ? colors.primary : Color::Transparent();
  style.normal.foreground = primary ? colors.on_primary : colors.on_surface;
  style.disabled.background = primary ? colors.surface_container_highest : Color::Transparent();
  style.disabled.foreground = colors.on_surface_variant;
  ThemeDefinition overrides;
  overrides.Set(style);
  return Theme(overrides, IconButton(icon, label).OnClick(action).With(Enabled{enabled}));
}

[[huxerui::composable]]
View PlaybackControls(MediaPlayer player, State<std::string> error_message) {
  const auto status = player.Status();
  const auto& colors = UseTheme().colors;
  auto seek_draft = UseState(std::optional<float>{});
  auto progress = UseState(MediaPlaybackProgress{});
  player.OnProgress([progress](const MediaPlaybackProgress& value) { progress = value; });
  const bool can_play = status.phase != MediaPlaybackPhase::Empty && status.phase != MediaPlaybackPhase::Failed;
  const bool can_seek = status.seekability == MediaSeekability::Seekable
      && status.duration && status.duration->count() > 0;
  const float duration = can_seek ? static_cast<float>(status.duration->count()) : 1.0F;
  const float position = std::clamp(
      seek_draft->value_or(static_cast<float>(progress->position.count())), 0.0F, duration);

  return Column {
    Row {
      Text(status.is_seeking ? "Seeking..." : status.is_buffering ? "Buffering..." : PhaseLabel(status.phase), TextRole::Label)
          .With(Foreground(colors.primary)),
      Spacer(),
      Text(TimeLabel(seek_draft->has_value() ? MediaTime(position) : progress->position) + " / "
          + (status.duration ? TimeLabel(*status.duration) : "--:--"), TextRole::Label)
          .With(Foreground(colors.on_surface_variant)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
    Slider(position)
        .Range(0.0F, duration)
        .OnStarted([seek_draft](float value) { seek_draft = value; })
        .OnChanged([seek_draft](float value) { seek_draft = value; })
        .OnCommitted([player, seek_draft, error_message](float value) {
          if (!player.SeekTo(MediaTime(value))) error_message = "Seeking is unavailable.";
          seek_draft = std::optional<float>{};
        })
        .OnCanceled([seek_draft] { seek_draft = std::optional<float>{}; })
        .With(Enabled{can_seek}, Semantics{.label = "Playback position"}),
    Row {
      TransportButton(app::images::rewind, "Back 10 seconds", can_seek, false, [player, seek_draft, error_message] {
        if (!player.SeekTo(MediaTime(std::max(0.0, player.Progress().position.count() - 10.0))))
          error_message = "Seeking is unavailable.";
        seek_draft = std::optional<float>{};
      }),
      TransportButton(status.play_when_ready ? app::images::pause : app::images::play,
          status.play_when_ready ? "Pause" : "Play", can_play, true, [player, error_message] {
            if (player.Status().play_when_ready) {
              if (!player.Pause()) error_message = "Playback cannot be paused right now.";
            } else if (!player.Play()) error_message = "Playback cannot start for the current media.";
          }),
      TransportButton(app::images::forward, "Forward 10 seconds", can_seek, false, [player, seek_draft, error_message] {
        const auto current = player.Progress();
        if (current.duration) {
          if (!player.SeekTo(MediaTime(std::min(current.duration->count(), current.position.count() + 10.0))))
            error_message = "Seeking is unavailable.";
        }
        seek_draft = std::optional<float>{};
      }),
    }.With(Spacing(24.0F), CrossAlign(CrossAxisAlignment::Center), MainAlign(MainAxisAlignment::Center)),
    Divider(),
    Flow {
      Chip(app::images::repeat, "Repeat", status.looping)
          .OnChanged([player, error_message](bool value) {
            if (!player.SetLooping(value)) error_message = "Repeat cannot be changed right now.";
          }),
      Chip(app::images::volume, "Mute", status.muted)
          .OnChanged([player, error_message](bool value) {
            if (!player.SetMuted(value)) error_message = "Mute cannot be changed right now.";
          }),
      Chip(app::images::forward, "2x", status.playback_rate > 1.5)
          .OnChanged([player, error_message](bool value) {
            if (!player.SetPlaybackRate(value ? 2.0 : 1.0)) error_message = "Playback speed cannot be changed right now.";
          }),
    }.With(Spacing(12.0F), MainAlign(MainAxisAlignment::Center)),
    Row {
      Image(app::images::volume).Tint(colors.on_surface_variant)
          .With(Frame{.width = 20.0F, .height = 20.0F}),
      Slider(static_cast<float>(status.volume))
          .OnChanged([player, error_message](float value) {
            if (!player.SetVolume(value)) error_message = "Volume cannot be changed right now.";
          })
          .With(Grow(), Semantics{.label = "Volume"}),
      Text(std::to_string(static_cast<int>(status.volume * 100)) + "%", TextRole::Label)
          .With(Frame{.width = 40.0F}, Foreground(colors.on_surface_variant)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Center)),
  }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View Diagnostics(MediaPlayer player, MediaCache cache) {
  auto expanded = UseState(false);
  auto progress_events = UseState(0);
  auto first_frames = UseState(0);
  player.OnProgress([progress_events](const MediaPlaybackProgress&) { progress_events += 1; });
  player.OnFirstFrame([first_frames] { first_frames += 1; });
  View details = Column {};
  if (expanded) {
    const auto status = player.Status();
    const auto progress = player.Progress();
    details = Column {
      Text::Format("Progress callbacks: {}", progress_events),
      Text::Format("First frames: {} (ready: {})", first_frames, status.first_frame_rendered ? "yes" : "no"),
      Text(status.video_size
          ? "Video size: " + std::to_string(static_cast<int>(status.video_size->width)) + "x"
              + std::to_string(static_cast<int>(status.video_size->height))
          : "Video size: unavailable"),
      Text(progress.buffered_ranges
          ? "Buffered ranges: " + std::to_string(progress.buffered_ranges->size())
          : "Buffered ranges: unavailable"),
      Text("Backend phase: " + std::string(PhaseLabel(status.phase))),
      Text(cache.IsValid() ? "Cache usage: " + ByteSizeLabel(cache.UsageBytes()) : "Cache: unavailable"),
    }.With(Spacing(8.0F), Padding(12.0F));
  }
  return Column {
    SecondaryAction(Button(expanded ? "Hide diagnostics" : "Show diagnostics")
        .OnClick([expanded] { expanded = !expanded; })),
    details,
  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Start));
}

[[huxerui::composable]]
View MediaPage(bool music, MediaCache cache) {
  MediaPlayerOptions player_options;
  player_options.buffer_profile = MediaBufferProfile::FastStart;
  if (cache.IsValid()) {
    player_options.cache = cache;
  }
  auto player = UseMediaPlayer(std::move(player_options));
  auto tasks = UseTaskScope();
  auto picker = UseService<FilePicker>();
  auto address = UseState(TextEditingValue::FromText(music ? "" : kSampleMp4Url));
  auto source_name = UseState(std::string{});
  auto error_message = UseState(std::string{});
  auto cache_notice = UseState(std::string{});
  auto prefetch_task = UseState(MediaPrefetchTask{});
  auto show_link = UseState(false);
  auto source_revision = UseState(0);
  const int revision = source_revision;
  const auto& colors = UseTheme().colors;
  const bool compact = UseViewportClass() == ViewportClass::Compact;

  Lifecycle([prefetch_task] {
    return [prefetch_task] { prefetch_task->Cancel(); };
  });

  if constexpr (media_preview::preview_audio_session_supported) {
    const bool has_source = !source_name->empty();
    Lifecycle([has_source] {
      auto audio_use = has_source ? media_preview::RetainPreviewAudioSession(false) : nullptr;
      return [audio_use = std::move(audio_use)]() mutable { audio_use.reset(); };
    }, has_source);
  }

  player.OnError([error_message](const MediaError& error) {
    error_message = (error.fatal ? "Error: " : "Notice: ") + error.message
        + (error.platform_code.empty() ? "" : " (" + error.platform_code + ")");
  });

  auto load_http = [player, source_name, error_message, source_revision](
                       std::string url, std::string label, std::string cache_key, std::string mime_type,
                       MediaTime start_position, bool autoplay) {
    try {
      error_message = std::string{};
      MediaHttpSource http{std::move(url), {}, std::move(cache_key), std::move(mime_type)};
      if (player.Prepare(MediaSource(std::move(http)), {.start_position = start_position, .use_cache = true})) {
        source_name = std::move(label);
        source_revision += 1;
        if (autoplay) {
          player.Play();
        }
      }
    } catch (const std::invalid_argument& error) {
      error_message = error.what();
    }
  };

  View link_editor = Column {};
  if (show_link) {
    link_editor = Column {
      TextField(address)
          .Placeholder(music ? "https://example.com/audio.mp3" : "https://example.com/video.mp4")
          .OnChanged([address](const TextEditingValue& value) { address = value; })
          .With(Semantics{.label = "Media URL"}),
      Flow {
        Button("Load URL").OnClick([load_http, address, music] {
          load_http(address->text, music ? "Network audio" : "Network video", PresetCacheKey(address->text),
                    PresetMimeType(address->text), MediaTime{}, true);
        }).With(Enabled{!address->text.empty()}),
        SecondaryAction(Button("Start at 10s").OnClick([load_http, address, music] {
          load_http(address->text, music ? "Network audio (10s)" : "Network video (10s)",
                    PresetCacheKey(address->text), PresetMimeType(address->text), MediaTime(10.0), true);
        }).With(Enabled{!address->text.empty()})),
        SecondaryAction(Button("Prefetch 1 MB").OnClick([cache, tasks, address, cache_notice, error_message, prefetch_task] {
          if (!cache.IsValid()) {
            cache_notice = "Media cache is not ready yet.";
            return;
          }
          try {
            error_message = std::string{};
            prefetch_task->Cancel();
            cache_notice = "Prefetching 1 MB...";
            MediaSource source(
                MediaHttpSource{address->text, {}, PresetCacheKey(address->text), PresetMimeType(address->text)});
            auto launched = cache.Prefetch(
                source, {.max_bytes = 1024ull * 1024ull},
                [tasks, cache_notice](const MediaPrefetchProgress& progress) {
                  const std::string line = "Prefetched " + ByteSizeLabel(progress.cached_bytes)
                      + (progress.total_bytes ? " / " + ByteSizeLabel(*progress.total_bytes) : "");
                  tasks.Post([cache_notice, line] { cache_notice = line; });
                },
                [tasks, cache, cache_notice, error_message](std::optional<MediaError> error) {
                  if (error) {
                    const std::string msg = error->message;
                    tasks.Post([cache_notice, error_message, msg] {
                      cache_notice = "Prefetch failed.";
                      error_message = "Prefetch error: " + msg;
                    });
                    return;
                  }
                  const std::uint64_t usage = cache.UsageBytes();
                  tasks.Post([cache_notice, usage] {
                    cache_notice = "Prefetch complete (cache: " + ByteSizeLabel(usage) + ")";
                  });
                });
            prefetch_task = std::move(launched);
          } catch (const std::exception& error) {
            error_message = error.what();
          }
        }).With(Enabled{cache.IsValid() && !address->text.empty()})),
        SecondaryAction(Button("Clear cache").OnClick([cache, cache_notice, prefetch_task] {
          prefetch_task->Cancel();
          cache.Clear();
          cache_notice = "Cache cleared (0 B)";
        }).With(Enabled{cache.IsValid()})),
      }.With(Spacing(10.0F)),
      Text(cache_notice->empty()
               ? (cache.IsValid() ? "Cache ready (" + ByteSizeLabel(cache.UsageBytes()) + " used). Load or prefetch a link."
                                  : "Load a direct media link to play.")
               : cache_notice.Get(),
           TextRole::Label)
          .With(Foreground(colors.on_surface_variant)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
  }

  View artwork = Column {};
  if (music) {
    const std::string& source_label = source_name;
    artwork = Column {
      Image(app::images::album).Fit(ImageFit::Contain)
          .With(Frame{.width = compact ? 176.0F : 240.0F, .height = compact ? 176.0F : 240.0F}),
      Text("MUSIC", TextRole::Label).With(Foreground(colors.primary)),
      Text(source_label.empty() ? "Your next favorite track" : source_label, TextRole::Title)
          .Align(TextAlign::Center),
      Text(source_name->empty() ? "Open an audio file and settle in." : "Audio playback", TextRole::Label)
          .Align(TextAlign::Center).With(Foreground(colors.on_surface_variant)),
    }.With(Spacing(12.0F), Padding(16.0F), CrossAlign(CrossAxisAlignment::Center));
  } else if (source_name->empty()) {
    artwork = Column {
      Image(app::images::video).With(Frame{.width = 56.0F, .height = 56.0F}),
      Text("A screen for your stories", TextRole::Title).Align(TextAlign::Center),
      Text("Open a video file or load a direct link.", TextRole::Label)
          .Align(TextAlign::Center).With(Foreground(colors.on_surface_variant)),
    }.With(Frame{.height = compact ? 210.0F : 320.0F}, Padding(20.0F), Spacing(16.0F),
        MainAlign(MainAxisAlignment::Center), CrossAlign(CrossAxisAlignment::Center),
        Background(Color::Rgb(10, 15, 24)), CornerRadius(16.0F));
  } else {
    artwork = Column {
      VideoSurface(player).With(Frame{.height = compact ? 210.0F : 360.0F}, Background(Color::Black())),
      Text(source_name, TextRole::Label).With(Padding(8.0F), Foreground(colors.on_surface_variant)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
  }

  return Column {
    Flow {
      Button(music ? "Open audio" : "Open video").OnClick([player, tasks, picker, source_name, error_message, source_revision, music] {
        tasks.Launch([player, picker, source_name, error_message, source_revision, music]() -> Task<void> {
          try {
            auto file = co_await picker->OpenFileAsync({
                .name = music ? "Audio" : "Video", .content_types = {music ? "audio/*" : "video/*"}});
            if (!file) co_return;
            error_message = std::string{};
            if (player.Prepare(MediaSource(*file))) {
              source_name = file->Name().empty() ? "Selected file" : file->Name();
              source_revision += 1;
            }
          } catch (const std::exception& error) { error_message = error.what(); }
        });
      }).With(Enabled{picker->CanOpenFiles()}),
      (!music ? View(SecondaryAction(Button("Online MP4").OnClick([load_http, address] {
        address = TextEditingValue::FromText(kSampleMp4Url);
        load_http(kSampleMp4Url, "Sintel Trailer (Online MP4)", kSampleMp4Key, "video/mp4", MediaTime{}, true);
      }))) : View{}),
      (!music ? View(SecondaryAction(Button("Online HLS").OnClick([load_http, address] {
        address = TextEditingValue::FromText(kSampleHlsUrl);
        load_http(kSampleHlsUrl, "Apple Bipbop (Online HLS)", kSampleHlsKey, "application/x-mpegURL", MediaTime{}, true);
      }))) : View{}),
      SecondaryAction(Button(show_link ? "Hide link" : "Open link")
          .OnClick([show_link] { show_link = !show_link; })),
      SecondaryAction(Button("Unload").OnClick([player, source_name, error_message, source_revision] {
        if (!player.Clear()) {
          error_message = "The current media could not be unloaded.";
          return;
        }
        source_name = std::string{};
        error_message = std::string{};
        source_revision += 1;
      }).With(Enabled{!source_name->empty()})),
    }.With(Spacing(12.0F)),
    link_editor,
    Column {
      artwork,
      PlaybackControls(player, error_message).Key(revision),
    }.With(Padding(compact ? 16.0F : 24.0F), Spacing(24.0F), CrossAlign(CrossAxisAlignment::Stretch),
        Background(colors.surface_container), CornerRadius(24.0F)),
    error_message->empty() ? View(Column {})
        : Text(error_message).With(Padding(16.0F), Foreground(colors.error),
            Border{colors.error, 1.0F}, CornerRadius(12.0F)),
    Diagnostics(player, cache).Key(revision),
  }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View LibraryPage(State<bool> browse, State<bool> multiple, State<std::shared_ptr<std::vector<FileReference>>> selection) {
  auto library = UseMediaLibrary();
  auto documents = UseService<FilePicker>();
  auto tasks = UseTaskScope();
  auto current = UseState(TaskHandle{});
  auto busy = UseState(false);
  auto capabilities = UseState(MediaLibraryCapabilities{});
  auto notice = UseState(std::string("Checking platform media support..."));
  auto temporary = UseApplication().Directories().temporary_directory;
  Lifecycle([tasks, library, capabilities, notice] {
    auto task = tasks.Launch([library, capabilities, notice]() -> Task<void> {
      auto result = co_await library.CapabilitiesAsync();
      if (!result.Succeeded()) notice = result.Error().message;
      else {
        capabilities = result.Value();
        if (!capabilities->CanPick()) notice = "The platform media picker is unavailable on this device.";
        else if (capabilities->max_selection_count == 1) {
          notice = "Choose one photo or video. Multiple selection is unavailable on this device.";
        }
        else notice = "Choose photos or videos from your library.";
      }
    });
    return [task] { task.Cancel(); };
  });
  const auto multiple_limit = std::min(3u, capabilities->max_selection_count);
  auto pick = [=](MediaFilter filter) {
    busy = true;
    current = tasks.Launch([=]() -> Task<void> {
      auto result = co_await library.PickAsync(SystemMediaPickerOptions{
          .filter = filter,
          .selection_limit = multiple ? multiple_limit : 1u,
      });
      if (!result.Succeeded()) notice = result.Error().message;
      else {
        auto chosen = std::move(result).Value();
        notice = chosen.empty() ? "Selection dismissed." : "Selected " + std::to_string(chosen.size()) + " item(s).";
        if (!chosen.empty()) selection = std::make_shared<std::vector<FileReference>>(std::move(chosen));
      }
      busy = false;
    });
  };
  auto save = [=](bool video, std::optional<FileReference> chosen = {}) {
    busy = true;
    current = tasks.Launch([=]() -> Task<void> {
      try {
        auto source = chosen ? chosen : co_await documents->OpenFileAsync({
            .name = video ? "Video" : "Image", .content_types = {video ? "video/*" : "image/*"}});
        if (!source) { notice = "File selection dismissed."; busy = false; co_return; }
        auto name = source->Name();
        for (auto& ch : name) if (ch == '/' || ch == '\\' || ch == ':' || static_cast<unsigned char>(ch) < 32) ch = '_';
        if (name.empty()) name = video ? "video.mp4" : "image.jpg";
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        struct TemporaryFile {
          File file;
          ~TemporaryFile() {
            if (!file.Delete()) std::cerr << "Could not remove temporary media file: " << file.Path() << '\n';
          }
        } staged{temporary.Child("media-preview-" + std::to_string(id) + "-" + name)};
        if (!(co_await source->ImportToAsync(staged.file))) {
          notice = "The selected file could not be copied.";
          busy = false;
          co_return;
        }
        auto result = co_await (video ? library.SaveVideoAsync(staged.file) : library.SaveImageAsync(staged.file));
        if (!result.Succeeded()) notice = result.Error().message;
        else notice = "Saved to your photo library. The source file was preserved.";
      } catch (const std::exception& error) { notice = error.what(); }
      busy = false;
    });
  };
  std::string names;
  const std::shared_ptr<std::vector<FileReference>>& selected_files = selection;
  for (const auto& file : *selected_files) {
    if (!names.empty()) names += "\n";
    names += file.Name();
  }
  const bool can_pick = capabilities->CanPick() && !busy;
  const bool can_save = capabilities->can_save && documents->CanOpenFiles() && !busy;
  return Column {
    Text("Photos & videos", TextRole::Title),
    Button("Browse media library").OnClick([browse] { browse = true; })
        .With(Enabled{capabilities->can_browse && !busy}),
    Button(multiple ? "Multiple selection (up to " + std::to_string(multiple_limit) + ")" :
        "Single selection")
        .OnClick([multiple] { multiple = !multiple; })
        .With(Enabled{!busy && (capabilities->can_browse || multiple_limit > 1)}),
    Flow {
      Button("Choose images").OnClick([pick] { pick(MediaFilter::Images); }).With(Enabled{can_pick}),
      Button("Choose videos").OnClick([pick] { pick(MediaFilter::Videos); }).With(Enabled{can_pick}),
      Button("Choose both").OnClick([pick] { pick(MediaFilter::ImagesAndVideos); }).With(Enabled{can_pick}),
    }.With(Spacing(12.0F)),
    Text(names.empty() ? "No media selected." : names),
    Button("Save first selection").OnClick([save, selection, notice] {
      const std::shared_ptr<std::vector<FileReference>>& files = selection;
      const auto& file = files->front();
      const auto type = file.ContentType().value_or("");
      if (!type.starts_with("image/") && !type.starts_with("video/")) {
        notice = "The selected item's media type is unknown. Use Save image or Save video instead.";
        return;
      }
      save(type.starts_with("video/"), file);
    }).With(Enabled{capabilities->can_save && !busy && !selected_files->empty()}),
    Text("Save a local file", TextRole::Title),
    Text("Choose a file to copy into the system photo library. Each save creates a new item.", TextRole::Label),
    Flow {
      Button("Save image...").OnClick([save] { save(false); }).With(Enabled{can_save}),
      Button("Save video...").OnClick([save] { save(true); }).With(Enabled{can_save}),
      Button("Cancel operation").OnClick([current, busy, notice] {
        current->Cancel();
        busy = false;
        notice = "Operation canceled. A save already committed by the system may still complete.";
      }).With(Enabled{busy}),
    }.With(Spacing(12.0F)),
    Text(notice),
  }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View FramesPage() {
  auto tasks = UseTaskScope();
  auto picker = UseService<FilePicker>();
  auto library = UseMediaLibrary();
  auto resources = UseService<Resources>();
  const auto temporary = UseApplication().Directories().temporary_directory;
  auto current = UseState(TaskHandle{});
  auto source = UseState(std::shared_ptr<const File>{});
  auto output = UseState(std::shared_ptr<const File>{});
  auto texture = UseState(std::shared_ptr<ExternalTexture>{});
  auto notice = UseState(std::string("Open a movie or audio file, or play the bundled MP4."));
  auto audio_mode = UseState(false);
  auto video_storage = UseState(VideoStorage::Cpu);
  auto audio_copy = UseState(false);
  auto busy = UseState(false);
  auto paused = UseState(false);
  auto position = UseState(0.0F);
  auto duration = UseState(0.0F);
  auto requested_seek = UseState(std::optional<float>{});
  auto seek_draft = UseState(std::optional<float>{});

  auto play = [=](std::shared_ptr<const File> staged, bool audio, VideoStorage storage) {
    current->Cancel();
    source = staged;
    output = std::shared_ptr<const File>{};
    texture = std::shared_ptr<ExternalTexture>{};
    audio_mode = audio;
    audio_copy = false;
    paused = false;
    position = 0.0F;
    duration = 0.0F;
    requested_seek = std::optional<float>{};
    seek_draft = std::optional<float>{};
    current = tasks.Launch([=]() -> Task<void> {
      try {
        media_preview::ClipControls controls{
            .reset_video = [texture, storage](Size size, const std::shared_ptr<ExternalTexture>& surface) {
              texture = surface ? surface : media_preview::MakeFrameTexture(size, storage);
            },
            .publish = [texture](const VideoFrame& frame) {
              const std::shared_ptr<ExternalTexture> image = texture;
              media_preview::PublishFrame(*image, frame);
            },
            .paused = [paused]() -> bool { return paused; },
            .take_seek = [requested_seek]() -> std::optional<float> {
              const std::optional<float> request = requested_seek;
              if (request) requested_seek = std::optional<float>{};
              return request;
            },
            .position = [position, duration](float at, float end) { position = at; duration = end; },
            .audio_info = [audio_copy, notice](bool can_copy, const std::optional<MediaAudioMetadata>& tags) {
              audio_copy = can_copy;
              if (tags && !tags->title.empty())
                notice = tags->artist.empty() ? tags->title : tags->title + " — " + tags->artist;
            },
        };
        if (audio) co_await media_preview::PlayAudio(staged, std::move(controls));
        else co_await media_preview::PlayContainer(staged, std::move(controls), storage);
      } catch (const std::exception& error) {
        notice = error.what();
      }
    });
  };

  auto open = [=](PreviewSource input) {
    if (busy) return;
    busy = true;
    tasks.Launch([=]() -> Task<void> {
      try {
        const bool sample = input == PreviewSource::Sample;
        const bool audio = input == PreviewSource::Audio;
        const bool from_photos = input == PreviewSource::Photos;
        std::optional<FileReference> chosen;
        if (from_photos) {
          auto selected = media_preview::Require(
              co_await library.PickAsync(SystemMediaPickerOptions{.filter = MediaFilter::Videos}));
          if (!selected.empty()) chosen = std::move(selected.front());
        } else if (!sample) {
          const auto filter = audio ? FilePickerFilter{.name = "Audio",
                                                       .extensions = {"m4a", "aac", "adts", "aif", "aiff", "caf", "w64", "ogg", "oga", "opus", "flac", "mp3", "webm", "mka"},
                                                       .content_types = {"audio/*", "application/ogg", "video/webm", "video/x-matroska"}}
                                    : FilePickerFilter{.name = "Movies", .extensions = {"mp4", "m4v", "mov", "webm", "mkv", "ts", "avi"},
                                                       .content_types = {"video/*"}};
          chosen = co_await picker->OpenFileAsync(filter);
        }
        if (sample || chosen) {
          auto staged = co_await media_preview::StageClip(temporary, std::move(chosen), resources, from_photos);
          notice = sample ? "Bundled H.264/AAC MP4" : audio ? "Selected audio" : "Selected movie";
          play(std::move(staged), audio, video_storage);
        }
      } catch (const std::exception& error) {
        notice = error.what();
      }
      busy = false;
    });
  };

  const std::shared_ptr<ExternalTexture> image = texture;
  const auto storage = video_storage.Get();
  const auto prepare = [=] {
    const std::shared_ptr<const File> input_file = source;
    const bool audio = audio_mode;
    if (busy || !input_file) return;
    output = std::shared_ptr<const File>{};
    busy = true;
    tasks.Launch([=]() -> Task<void> {
      try {
        if (audio) output = co_await media_preview::CopyAudioClip(input_file, temporary);
        else output = co_await media_preview::CopyClip(input_file, temporary);
        notice = "Copy reopened successfully.";
      } catch (const std::exception& error) {
        notice = error.what();
      }
      busy = false;
    });
  };
  const bool can_prepare = !busy && bool(source.Get());
  const bool can_save = !busy && bool(output.Get()) && picker->CanSaveFiles();
  return Column {
    Text("File preview", TextRole::Title),
    (image ? Image(image).Fit(ImageFit::Contain).With(Frame{.width = 300.0F, .height = 180.0F}) : View{}),
    Slider(seek_draft->value_or(position)).Range(0.0F, std::max(0.01F, float(duration)))
        .OnChanged([seek_draft](float value) { seek_draft = value; })
        .OnCommitted([requested_seek, seek_draft](float value) {
          requested_seek = value;
          seek_draft = std::optional<float>{};
        })
        .OnCanceled([seek_draft] { seek_draft = std::optional<float>{}; })
        .With(Enabled{duration > 0}, Semantics{.label = "Preview position"}),
    Flow {
      (media_preview::gpu_video_supported ? Button(storage == VideoStorage::Platform ? "GPU video" : "CPU video")
          .OnClick([=] {
            const auto next = storage == VideoStorage::Platform ? VideoStorage::Cpu : VideoStorage::Platform;
            video_storage = next;
            const std::shared_ptr<const File> input_file = source;
            if (input_file && !audio_mode) play(input_file, false, next);
          }).With(Enabled{!busy && !audio_mode}) : View{}),
      Button("Open movie").OnClick([open] { open(PreviewSource::Movie); })
          .With(Enabled{media_preview::frame_texture_supported && picker->CanOpenFiles() && !busy}),
      (photos_preview_supported ? Button("Open from Photos").OnClick([open] { open(PreviewSource::Photos); })
          .With(Enabled{!busy}) : View{}),
      Button("Open audio").OnClick([open] { open(PreviewSource::Audio); }).With(Enabled{picker->CanOpenFiles() && !busy}),
      Button("Play sample").OnClick([open] { open(PreviewSource::Sample); })
          .With(Enabled{media_preview::frame_texture_supported && !busy}),
      Button(paused ? "Resume" : "Pause").OnClick([paused] { paused = !paused; })
          .With(Enabled{duration > 0 || (audio_mode && position > 0)}),
      Button(audio_mode ? "Copy Audio" : "Copy Movie").OnClick(prepare)
          .With(Enabled{can_prepare && (!audio_mode || audio_copy)}),
      Button(audio_mode ? "Save Audio" : "Save Movie").OnClick([=] {
        const std::shared_ptr<const File> output_file = output;
        if (busy || !output_file) return;
        const bool audio = audio_mode;
        busy = true;
        tasks.Launch([=]() -> Task<void> {
          try {
            const auto name = output_file->Name();
            const auto extension = name.substr(name.find_last_of('.') + 1);
            const auto result = co_await picker->SaveFileAsync(*output_file, {
                .suggested_name = "preview-copy." + extension,
                .filter = {.name = audio ? "Audio" : "Movie", .extensions = {extension},
                           .content_types = {audio ? "audio/*" : "video/*"}}});
            notice = audio ? (result.saved ? "Audio saved." : "Audio was not saved.")
                           : (result.saved ? "Movie saved." : "Movie was not saved.");
          } catch (const std::exception& error) {
            notice = error.what();
          }
          busy = false;
        });
      }).With(Enabled{can_save}),
    }.With(Spacing(10.0F)),
    Text(notice),
  }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View MediaContent() {
  auto selected = UseState(std::size_t{0});
  auto browse = UseState(false);
  auto multiple = UseState(false);
  auto library_selection = UseState(std::make_shared<std::vector<FileReference>>());
  auto preview_cache = UseState(MediaCache{});
  Lifecycle([preview_cache] {
    try {
      preview_cache = MediaCache::Open({.max_bytes = 64ull * 1024ull * 1024ull});
    } catch (...) {
    }
    return [] {};
  });
  const MediaCache cache = preview_cache.Get();
  const std::size_t page = selected;
  const bool compact = UseViewportClass() == ViewportClass::Compact;
  return browse ? MediaLibraryPicker({
    .selection_limit = multiple.Get() ? 3u : 1u,
    .title = "Photos & videos",
    .style = {.confirm_button = UseEnvironment<ButtonStyle>(), .grid_columns = 3, .grid_spacing = 2.0F},
    .on_confirm = [browse, library_selection](std::vector<FileReference> files) {
      library_selection = std::make_shared<std::vector<FileReference>>(std::move(files));
      browse = false;
    },
    .on_cancel = [browse] { browse = false; },
  }) : View(Column {
    TopAppBar("Media"),
    ScrollView(Column {
      Text("HUXERUI / MEDIA PREVIEW", TextRole::Label).With(Foreground(UseTheme().colors.on_surface_variant)),
      Tabs({"Video", "Music", "Library", "Frames"}, selected).OnChanged([selected](std::size_t index) { selected = index; }),
      (page == 3 ? FramesPage() :
       page == 2 ? LibraryPage(browse, multiple, library_selection) : MediaPage(page == 1, cache))
          .Key(page * 2 + (cache.IsValid() ? 1 : 0)),
      Text("Switching pages stops playback and clears the current source.", TextRole::Label)
          .With(Foreground(UseTheme().colors.on_surface_variant)),
    }.With(Frame{.max_width = 1000.0F}, Padding(compact ? 16.0F : 32.0F),
        Spacing(20.0F), CrossAlign(CrossAxisAlignment::Stretch))).With(Grow()),
  }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(UseTheme().colors.background)));
}

[[huxerui::composable]]
View PreviewTheme() {
  const auto& colors = UseTheme().colors;
  constexpr float action_height = 44.0F;
  constexpr float action_radius = action_height / 2.0F;
  constexpr float icon_size = 24.0F;
  const auto action_padding = EdgeInsets::Symmetric(16.0F, 10.0F);

  auto button = UseEnvironment<ButtonStyle>();
  button.normal.background = colors.primary;
  button.normal.foreground = colors.on_primary;
  button.disabled.background = colors.surface_container_highest;
  button.disabled.foreground = colors.on_surface_variant;
  button.minimum_height = action_height;
  button.normal.corner_radii = CornerRadii(action_radius);
  button.padding = action_padding;

  auto chip = UseEnvironment<ChipStyle>();
  chip.normal.background = colors.surface;
  chip.normal.foreground = colors.on_surface;
  chip.selected.background = colors.primary;
  chip.selected.foreground = colors.on_primary;
  chip.disabled.background = colors.surface_container;
  chip.disabled_selected.background = colors.surface_container_highest;
  chip.disabled.foreground = colors.on_surface_variant;
  chip.disabled_selected.foreground = colors.on_surface_variant;
  auto outline = colors.on_surface_variant;
  outline.alpha = 0.3F;
  chip.normal.border = Border{outline, 1.0F};
  chip.selected.border = Border{colors.primary, 1.0F};
  chip.disabled.border = chip.normal.border;
  chip.disabled_selected.border = chip.normal.border;
  chip.minimum_height = action_height;
  chip.normal.corner_radii = button.normal.corner_radii;
  chip.padding = action_padding;
  chip.label_style.font = button.label_style.font;
  chip.icon_size = icon_size;
  chip.icon_spacing = 8.0F;

  auto icon_button = UseEnvironment<IconButtonStyle>();
  icon_button.normal.foreground = colors.on_surface;
  icon_button.disabled.foreground = colors.on_surface_variant;
  icon_button.minimum_interactive_size = action_height;
  icon_button.state_layer_size = action_height;
  icon_button.normal.corner_radii = CornerRadii(action_radius);
  icon_button.icon_size = icon_size;

  ThemeDefinition overrides;
  overrides.Set(button).Set(chip).Set(icon_button);
  return Theme(overrides, MediaContent());
}

[[huxerui::composable]]
View PreviewAppearance() {
  return Theme(
      UseSystemThemeBrightness() == ThemeBrightness::Dark ? HuxerDarkThemeDefinition() : HuxerThemeDefinition(),
      PreviewTheme()
  );
}

} // namespace

View App() { return PreviewAppearance(); }

const Application application{
    App,
    {
        .window = {
            .title = "Media Preview",
            .initial_size = {1040.0F, 900.0F},
        },
        .application_hooks = {
            huxerui::media::Install,
        },
    }
};
