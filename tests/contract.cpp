#include <huxerui/media_player.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "cache/backend.h"
#include "cache/cache_store.h"
#include "cache/hls_playlist.h"
#include "player/state.h"
#include "player/video_geometry.h"

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace huxerui;
using namespace huxerui::media;
using namespace huxerui::media::detail;

namespace {

int assertions = 0;

void Check(bool condition, const char* message) {
  ++assertions;
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template <class Error, class Function> void Throws(Function function) {
  try {
    function();
  } catch (const Error&) {
    ++assertions;
    return;
  }
  throw std::runtime_error("Expected exception was not thrown");
}

class DummyTexture final : public ExternalTexture {
public:
  explicit DummyTexture(Size size) : ExternalTexture(size) {}

  Task<std::optional<Bitmap>> SnapshotAsync() const override {
    co_return std::nullopt;
  }
};

class FakePlayer final : public PlayerBackend {
public:
  std::uint64_t generation = 0;
  std::uint64_t seek_id = 0;
  int prepares = 0;
  int plays = 0;
  int pauses = 0;
  int clears = 0;
  int seeks = 0;
  MediaTime target{};
  MediaSeekMode seek_mode = MediaSeekMode::Default;
  MediaPrepareOptions last_prepare_options{};
  double last_rate = 1.0;
  MediaAudioPolicy last_audio_policy = MediaAudioPolicy::ExclusiveWhenAudible;
  std::shared_ptr<ExternalTexture> current_texture = std::make_shared<DummyTexture>(Size{1920.0F, 1080.0F});
  PlayerSnapshot snapshot{
      .progress = {MediaTime(0), MediaTime(10), std::vector<MediaTimeRange>{{MediaTime(0), MediaTime(10)}}, {}},
      .seekability = MediaSeekability::Seekable,
      .has_audio = true,
      .has_video = true,
      .video_size = Size{1920.0F, 1080.0F}};

  void Prepare(const MediaSource&, const MediaPrepareOptions& options, std::uint64_t value) override {
    generation = value;
    last_prepare_options = options;
    ++prepares;
  }

  void Clear() noexcept override {
    ++clears;
  }

  void Play() override {
    ++plays;
  }

  void Pause() override {
    ++pauses;
  }

  void Seek(MediaTime position, MediaSeekMode mode, std::uint64_t id) override {
    target = position;
    seek_mode = mode;
    seek_id = id;
    ++seeks;
  }

  void SetVolume(double, bool) override {}

  void SetPlaybackRate(double rate) override {
    last_rate = rate;
  }

  void SetAudioPolicy(MediaAudioPolicy policy) override {
    last_audio_policy = policy;
  }

  void Poll() override {
    Send(PlayerEventKind::Update);
  }

  std::shared_ptr<ExternalTexture> Texture() override {
    return current_texture;
  }

  void Send(PlayerEventKind kind) {
    emit({.generation = generation, .kind = kind, .snapshot = snapshot, .seek_id = seek_id});
  }
};

struct Fixture {
  std::deque<std::function<void()>> queue;
  int poll_starts = 0;
  int poll_stops = 0;
  std::shared_ptr<PlayerImpl> state = std::make_shared<PlayerImpl>(
      [this](std::function<void()> callback) { queue.push_back(std::move(callback)); },
      [this](std::weak_ptr<PlayerImpl>) -> std::function<void()> {
        ++poll_starts;
        return [this] { ++poll_stops; };
      });
  MediaPlayer player = InternalAccess::WrapPlayer(state);
  std::shared_ptr<FakePlayer> backend = std::make_shared<FakePlayer>();

  Fixture() {
    state->Attach(backend);
    Drain();
  }

  ~Fixture() {
    state->Detach();
  }

  void Drain() {
    int iterations = 0;
    while (!queue.empty()) {
      Check(++iterations < 1000, "Event queue did not converge");
      auto callback = std::move(queue.front());
      queue.pop_front();
      callback();
    }
  }

  void Prepare(MediaPrepareOptions options = {}) {
    Check(player.Prepare(MediaSource(MediaHttpSource{"https://example.test/media.mp4", {}}), options),
          "Prepare rejected");
  }

  void Ready(MediaPrepareOptions options = {}) {
    Prepare(options);
    backend->Send(PlayerEventKind::Ready);
    Drain();
  }
};

void TestSourceValidation() {
  Throws<std::invalid_argument>([] { MediaSource(MediaHttpSource{"not a URL", {}}); });
  Throws<std::invalid_argument>([] { MediaSource(MediaHttpSource{"file:///tmp/a", {}}); });
  Throws<std::invalid_argument>(
      [] { MediaSource(MediaHttpSource{"https://example.test/a", {{"X-Test", "a\r\nb"}}}); });
  Throws<std::invalid_argument>([] { MediaSource(MediaHttpSource{"https://example.test/a", {{"bad name", "a"}}}); });
  Throws<std::invalid_argument>(
      [] { MediaSource(MediaHttpSource{"https://example.test/a", {}, "bad\nkey", {}}); });
  Throws<std::invalid_argument>(
      [] { MediaSource(MediaHttpSource{"https://example.test/a", {}, "ok-key", "video/mp4\r\n"}); });
  MediaSource valid(MediaHttpSource{"https://example.test/stream?token=1", {{"Authorization", "Bearer abc"}},
                                    "drama:ep1", "application/x-mpegURL"});
  Check(EffectiveCacheKey(std::get<MediaHttpSource>(InternalAccess::Source(valid))) == "drama:ep1",
        "Explicit cache_key was not preserved");
}

void TestPlaybackLifecycleAndPolling() {
  Fixture f;
  Check(f.player.IsOpen(), "Open player reported closed");
  Check(f.player == f.player, "Player identity changed");
  Check(!f.player.Play(), "Empty player accepted Play");
  Check(!f.player.SeekTo(MediaTime(0)), "Empty player accepted Seek");
  Check(f.poll_starts == 0, "Empty player started idle polling");

  Throws<std::invalid_argument>([&] { return f.player.SetVolume(1.1); });
  Throws<std::invalid_argument>([&] { return f.player.SetVolume(std::numeric_limits<double>::quiet_NaN()); });
  Throws<std::invalid_argument>([&] { return f.player.SetPlaybackRate(0.0); });
  Throws<std::invalid_argument>([&] { return f.player.SetPlaybackRate(4.5); });
  Throws<std::invalid_argument>([&] { return f.player.SeekTo(MediaTime(-1)); });
  Throws<std::invalid_argument>([&] { return f.player.SeekTo(MediaTime(INFINITY)); });
  Throws<std::invalid_argument>([&] {
    return f.player.Prepare(MediaSource(MediaHttpSource{"https://example.test/a.mp4", {}}),
                            {.start_position = MediaTime(-1)});
  });

  f.Prepare({.start_position = MediaTime(12.5), .use_cache = false});
  Check(f.backend->clears == 0, "Prepare destroyed or cleared backend instead of reusing engine");
  Check(f.backend->last_prepare_options.start_position == MediaTime(12.5), "start_position was not forwarded");
  Check(!f.backend->last_prepare_options.use_cache, "use_cache was not forwarded");
  Check(f.poll_starts == 1 && f.poll_stops == 0, "Preparing did not activate polling");
  Check(f.player.Play(), "Preparing player rejected Play");
  Check(f.backend->plays == 0, "Playback started before readiness");
  Check(f.player.Pause(), "Preparing player rejected Pause");

  f.backend->Send(PlayerEventKind::Ready);
  f.Drain();
  Check(f.backend->plays == 0, "Pause did not cancel play intention");
  Check(f.player.Status().phase == MediaPlaybackPhase::Ready, "Prepare did not reach Ready");
  Check(f.poll_stops == 1, "Prewarmed Ready player kept polling while idle");
  Check(!f.player.Status().first_frame_rendered && !f.player.VideoTexture(),
        "VideoTexture exposed before first frame rendered");

  int first_frames = 0;
  auto first_frame_sub = f.player.SubscribeFirstFrame([&] { ++first_frames; });
  f.backend->Send(PlayerEventKind::FirstFrame);
  f.backend->Send(PlayerEventKind::FirstFrame);
  f.Drain();
  Check(first_frames == 1 && f.player.Status().first_frame_rendered && f.player.VideoTexture() == f.backend->current_texture,
        "FirstFrame did not publish texture exactly once");

  // Second Prepare must hide previous texture immediately to prevent stale frame flash.
  f.Prepare();
  Check(f.backend->clears == 0, "Back-to-back Prepare must reuse backend engine without Clear");
  Check(!f.player.Status().first_frame_rendered && !f.player.VideoTexture(),
        "Prepare did not hide previous VideoTexture");

  f.backend->Send(PlayerEventKind::Ready);
  f.Drain();
  Check(f.player.Play(), "Ready player rejected Play");
  f.backend->Send(PlayerEventKind::Playing);
  f.Drain();
  Check(f.player.Status().phase == MediaPlaybackPhase::Playing, "Platform playback did not update phase");
  Check(f.state->polling_active, "Playing did not activate polling");

  // Moving a MediaSubscription must leave the moved-from handle inert so destroying it does not unsubscribe.
  int progress_events = 0;
  MediaSubscription moved_progress;
  {
    auto initial_progress = f.player.SubscribeProgress([&](const MediaPlaybackProgress&) { ++progress_events; });
    MediaSubscription constructed_progress(std::move(initial_progress));
    Check(!initial_progress.IsActive() && constructed_progress.IsActive(),
          "Move-constructed MediaSubscription left source active");
    moved_progress = std::move(constructed_progress);
    Check(!constructed_progress.IsActive() && moved_progress.IsActive(),
          "Move-assigned MediaSubscription left source active");
  }
  f.Drain();
  Check(progress_events == 1, "Initial progress notification did not survive MediaSubscription moves");

  // Low-frequency Status subscription must NOT fire when only position advances.
  int status_events = 0;
  auto status_sub = f.player.SubscribeStatus([&](const MediaPlayerStatus&) { ++status_events; });
  f.Drain();
  Check(status_events == 1, "Initial status notification missing");
  f.backend->snapshot.progress.position = MediaTime(3.0);
  f.backend->Send(PlayerEventKind::Update);
  f.Drain();
  Check(status_events == 1, "High-frequency position tick triggered low-frequency Status notification");
  Check(progress_events == 2, "Moved MediaSubscription stopped receiving progress updates");
  Check(f.player.Progress().position == MediaTime(3.0), "Progress position did not update");
  moved_progress.Cancel();
  Check(!moved_progress.IsActive(), "Canceled progress MediaSubscription still active");

  // EstimatedPosition extrapolates smoothly with playback_rate and clamps to duration.
  Check(f.player.SetPlaybackRate(2.0) && f.backend->last_rate == 2.0, "SetPlaybackRate failed");
  f.state->progress.sampled_at = std::chrono::steady_clock::now() - std::chrono::milliseconds(500);
  const double estimated = f.player.EstimatedPosition().count();
  Check(estimated >= 3.8 && estimated <= 4.6, "EstimatedPosition did not extrapolate with 2x playback rate");
  f.state->progress.sampled_at = std::chrono::steady_clock::now() - std::chrono::seconds(20);
  Check(f.player.EstimatedPosition() == MediaTime(10.0), "EstimatedPosition was not clamped to duration");

  // Pausing stops polling and freezes EstimatedPosition.
  Check(f.player.Pause(), "Pause rejected");
  f.backend->Send(PlayerEventKind::Paused);
  f.Drain();
  Check(!f.state->polling_active, "Paused player kept polling");
  Check(f.player.EstimatedPosition() == MediaTime(3.0), "Paused EstimatedPosition kept advancing");

  // Preferences survive Prepare and Clear.
  Check(f.player.SetVolume(0.4) && f.player.SetMuted(true) && f.player.SetLooping(true) &&
            f.player.SetAudioPolicy(MediaAudioPolicy::Mix),
        "Preference setters failed");
  Check(f.backend->last_audio_policy == MediaAudioPolicy::Mix, "SetAudioPolicy not forwarded");
  f.Prepare();
  const auto kept = f.player.Status();
  Check(kept.volume == 0.4 && kept.muted && kept.looping && kept.playback_rate == 2.0 &&
            kept.audio_policy == MediaAudioPolicy::Mix,
        "Prepare discarded preferences");

  // Autoplay Prepare + Play keeps polling active across Ready -> Playing without churn.
  f.Prepare();
  Check(f.player.Play(), "Autoplay Prepare rejected Play");
  const int stops_before_ready = f.poll_stops;
  f.backend->Send(PlayerEventKind::Ready);
  f.Drain();
  Check(f.poll_stops == stops_before_ready && f.state->polling_active,
        "Autoplay Ready stopped polling before Playing");
  f.backend->Send(PlayerEventKind::Playing);
  f.Drain();
  Check(f.state->polling_active, "Autoplay Playing lost polling");

  // RAII MediaSubscription cancellation works cleanly.
  status_sub.Cancel();
  Check(!status_sub.IsActive(), "Canceled MediaSubscription still active");
  first_frame_sub.Cancel();
  f.player.Close();
  Check(!f.player.IsOpen() && !f.player.Play() && !f.player.Clear(), "Closed handle remained active");
}

void TestSeekLoopAndErrors() {
  {
    Fixture f;
    f.Ready();
    Check(f.player.SeekTo(MediaTime(3), MediaSeekMode::Fast), "Fast seek rejected");
    Check(f.backend->seek_mode == MediaSeekMode::Fast, "SeekMode::Fast not forwarded");
    const auto first = f.backend->seek_id;
    Check(f.player.SeekTo(MediaTime(5), MediaSeekMode::Fast), "Second seek rejected");
    Check(f.player.SeekTo(MediaTime(8), MediaSeekMode::Exact), "Third seek rejected");
    Check(f.backend->seeks == 1, "Intermediate seeks were not coalesced");
    f.backend->snapshot.progress.position = MediaTime(3);
    f.backend->Send(PlayerEventKind::Seeked);
    f.Drain();
    Check(f.backend->seeks == 2 && f.backend->target == MediaTime(8) && f.backend->seek_mode == MediaSeekMode::Exact,
          "Latest seek target or mode was lost");
    Check(f.player.Status().is_seeking, "Intermediate seek reported completion");
    f.state->Receive({.generation = f.backend->generation,
                      .kind = PlayerEventKind::Seeked,
                      .snapshot = f.backend->snapshot,
                      .seek_id = first});
    Check(f.player.Status().is_seeking, "Stale seek callback completed a newer seek");
    f.backend->snapshot.progress.position = MediaTime(8);
    f.backend->Send(PlayerEventKind::Seeked);
    f.Drain();
    Check(!f.player.Status().is_seeking && f.player.Progress().position == MediaTime(8),
          "Seek completion was not published");
    Check(f.player.SeekTo(MediaTime(20)) && f.backend->target == MediaTime(10), "Seek was not clamped to duration");
  }
  {
    Fixture f;
    f.Ready();
    int ended = 0;
    auto ended_sub = f.player.SubscribeEnded([&] { ++ended; });
    Check(f.player.SetLooping(true) && f.player.Play(), "Loop setup rejected");
    f.backend->Send(PlayerEventKind::Ended);
    f.Drain();
    Check(ended == 0 && f.player.Status().is_seeking, "Loop emitted Ended");
    f.backend->Send(PlayerEventKind::Seeked);
    f.Drain();
    Check(f.backend->plays == 2, "Loop did not resume after loop seek");
    (void)ended_sub;
  }
  {
    Fixture f;
    f.Ready();
    int errors = 0;
    auto err_sub = f.player.SubscribeError([&](const MediaError& error) {
      Check(error.fatal && error.code == MediaErrorCode::Decode, "Unexpected error payload");
      ++errors;
    });
    const MediaError failure{MediaErrorCode::Decode, "decode failed", {}, true};
    f.state->Receive({.generation = f.backend->generation, .kind = PlayerEventKind::Error, .error = failure});
    f.state->Receive({.generation = f.backend->generation, .kind = PlayerEventKind::Error, .error = failure});
    f.Drain();
    Check(errors == 1 && f.player.Status().error == failure && f.player.Status().phase == MediaPlaybackPhase::Failed,
          "Fatal error was not retained exactly once");
    Check(!f.player.Play(), "Failed source accepted implicit retry");
    Check(f.player.Clear(), "Clear rejected");
    Check(!f.player.Status().error && f.player.Status().phase == MediaPlaybackPhase::Empty,
          "Clear did not reset error state");
    (void)err_sub;
  }
}

void TestCacheStoreAndHlsParser() {
  const auto dir = std::filesystem::temp_directory_path() /
                   ("huxerui-media-cache-test-" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  try {
    {
      CacheStore store(dir, 100);
      const std::string data_a(60, 'A');
      const std::string data_b(60, 'B');
      Check(store.WritePrefix("keyA", "groupA", 0, reinterpret_cast<const std::uint8_t*>(data_a.data()), 30, 60,
                              "video/mp4"),
            "Initial prefix write failed");
      Check(store.WritePrefix("keyA", "groupA", 20, reinterpret_cast<const std::uint8_t*>(data_a.data()) + 20, 40, 60,
                              "video/mp4"),
            "Overlapping prefix extension failed");
      Check(store.UsageBytes() == 60, "Cache usage mismatch after overlapping write");
      std::string out;
      std::string ctype;
      Check(store.ReadComplete("keyA", out, &ctype) && out == data_a && ctype == "video/mp4",
            "ReadComplete did not return exact cached data");

      // Writing keyB (60 bytes) exceeds 100-byte LRU limit and evicts keyA.
      Check(store.PutComplete("keyB", "groupB", reinterpret_cast<const std::uint8_t*>(data_b.data()), 60, "video/mp4"),
            "PutComplete keyB failed");
      Check(store.UsageBytes() == 60 && !store.Lookup("keyA").has_value() && store.Lookup("keyB").has_value(),
            "LRU eviction did not enforce max_bytes");

      store.EvictGroup("groupB");
      Check(store.UsageBytes() == 0, "EvictGroup did not reclaim bytes");
    }

    // HLS parser & rewriter verification.
    Check(IsHlsSource("https://cdn.example/video/index.m3u8?exp=123", {}), "HLS .m3u8 URL not detected");
    Check(IsHlsSource("https://cdn.example/play?id=42", "application/x-mpegURL"), "HLS MIME hint not detected");
    Check(ResolveUri("https://cdn.example/a/b/master.m3u8", "../c/seg0.ts") == "https://cdn.example/a/c/seg0.ts",
          "Relative URI resolution failed");
    const std::string playlist = "#EXTM3U\n"
                                 "#EXT-X-VERSION:7\n"
                                 "#EXT-X-MAP:URI=\"init.mp4\"\n"
                                 "#EXTINF:4.0,\n"
                                 "seg0.m4s\n"
                                 "#EXTINF:4.0,\n"
                                 "seg1.m4s\n";
    const auto parsed = ParseHlsPlaylist(playlist, "https://cdn.example/hls/ep1/index.m3u8");
    Check(!parsed.is_master && parsed.init_segment_urls.size() == 1 &&
              parsed.init_segment_urls[0] == "https://cdn.example/hls/ep1/init.mp4" &&
              parsed.media_segment_urls.size() == 2 &&
              parsed.media_segment_urls[1] == "https://cdn.example/hls/ep1/seg1.m4s",
          "HLS playlist parsing mismatch");
    const std::string rewritten = RewriteHlsPlaylist(
        playlist, "https://cdn.example/hls/ep1/index.m3u8",
        [](std::string_view url, bool) { return "http://127.0.0.1:9999/m?u=" + std::string(url); });
    Check(rewritten.find("#EXT-X-MAP:URI=\"http://127.0.0.1:9999/m?u=https://cdn.example/hls/ep1/init.mp4\"") !=
                  std::string::npos &&
              rewritten.find("http://127.0.0.1:9999/m?u=https://cdn.example/hls/ep1/seg0.m4s") != std::string::npos,
          "HLS playlist URI rewriting mismatch");
  } catch (...) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    throw;
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
void TestMediaCachePrefetchAndProxyEndToEnd() {
  // Spin up a minimal local HTTP Range origin server requiring X-Auth header.
  const int server_sock = ::socket(AF_INET, SOCK_STREAM, 0);
  Check(server_sock >= 0, "Could not create origin test socket");
  int reuse = 1;
  ::setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  Check(::bind(server_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(server_sock, 16) == 0,
        "Origin test server bind/listen failed");
  socklen_t len = sizeof(addr);
  Check(::getsockname(server_sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "Origin getsockname failed");
  const std::uint16_t origin_port = ntohs(addr.sin_port);

  std::string payload(8192, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('a' + (i % 26));
  }
  std::atomic<bool> stop_origin{false};
  std::atomic<int> origin_hits{0};
  std::thread origin_thread([&] {
    while (!stop_origin.load()) {
      sockaddr_in peer{};
      socklen_t peer_len = sizeof(peer);
      const int client = ::accept(server_sock, reinterpret_cast<sockaddr*>(&peer), &peer_len);
      if (client < 0) {
        break;
      }
      if (stop_origin.load()) {
        ::close(client);
        break;
      }
      char req_buf[4096]{};
      const auto n = ::recv(client, req_buf, sizeof(req_buf) - 1, 0);
      if (n <= 0) {
        ::close(client);
        continue;
      }
      const std::string req(req_buf, static_cast<std::size_t>(n));
      ++origin_hits;
      if (req.find("X-Auth: secret-drama-token") == std::string::npos &&
          req.find("x-auth: secret-drama-token") == std::string::npos) {
        const std::string resp = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ::send(client, resp.data(), resp.size(), 0);
        ::close(client);
        continue;
      }
      if (req.find("GET /redirect-hls ") != std::string::npos) {
        const std::string resp = "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(origin_port) +
                                 "/cdn/v2/index.m3u8\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ::send(client, resp.data(), resp.size(), 0);
        ::close(client);
        continue;
      }
      if (req.find("GET /cdn/v2/index.m3u8 ") != std::string::npos) {
        const std::string body = "#EXTM3U\n#EXT-X-VERSION:3\n#EXTINF:4.0,\nseg0.ts\n#EXT-X-ENDLIST\n";
        std::ostringstream resp;
        resp << "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: " << body.size()
             << "\r\nConnection: close\r\n\r\n"
             << body;
        const std::string raw = resp.str();
        ::send(client, raw.data(), raw.size(), 0);
        ::close(client);
        continue;
      }
      if (req.find("GET /cdn/v2/seg0.ts ") != std::string::npos) {
        const std::string seg_body = "TSSEG0-REDIRECTED-PAYLOAD";
        std::ostringstream resp;
        resp << "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nContent-Length: " << seg_body.size()
             << "\r\nConnection: close\r\n\r\n"
             << seg_body;
        const std::string raw = resp.str();
        ::send(client, raw.data(), raw.size(), 0);
        ::close(client);
        continue;
      }
      std::size_t start = 0;
      std::size_t end = payload.size() - 1;
      bool partial = false;
      if (const auto r = req.find("Range: bytes="); r != std::string::npos) {
        partial = true;
        const auto dash = req.find('-', r + 13);
        const auto cr = req.find('\r', r + 13);
        start = std::stoull(req.substr(r + 13, dash - (r + 13)));
        if (dash + 1 < cr) {
          end = std::min<std::size_t>(payload.size() - 1, std::stoull(req.substr(dash + 1, cr - (dash + 1))));
        }
      }
      std::ostringstream resp;
      if (partial) {
        resp << "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " << start << '-' << end << '/' << payload.size()
             << "\r\n";
      } else {
        resp << "HTTP/1.1 200 OK\r\n";
      }
      resp << "Accept-Ranges: bytes\r\nContent-Type: video/mp4\r\nContent-Length: " << (end - start + 1)
           << "\r\nConnection: close\r\n\r\n";
      const std::string head = resp.str();
      ::send(client, head.data(), head.size(), 0);
      ::send(client, payload.data() + start, end - start + 1, 0);
      ::close(client);
    }
  });

  const auto cache_dir = std::filesystem::temp_directory_path() /
                         ("huxerui-media-proxy-test-" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  try {
    auto cache = MediaCache::Open({.directory = cache_dir.string(), .max_bytes = 1024 * 1024});
    Check(cache.IsValid(), "MediaCache::Open returned invalid handle");

    // 1. Prefetch leading 4096 bytes with custom header & stable cache_key.
    std::mutex done_mutex;
    std::condition_variable done_cv;
    bool done = false;
    std::optional<MediaError> prefetch_error;
    MediaSource ep1(MediaHttpSource{"http://127.0.0.1:" + std::to_string(origin_port) + "/ep1.mp4?token=old",
                                    {{"X-Auth", "secret-drama-token"}},
                                    "shortdrama:ep1",
                                    "video/mp4"});
    auto task = cache.Prefetch(
        ep1, {.max_bytes = 4096}, {}, [&](std::optional<MediaError> err) {
          std::lock_guard lock(done_mutex);
          prefetch_error = std::move(err);
          done = true;
          done_cv.notify_all();
        });
    {
      std::unique_lock lock(done_mutex);
      Check(done_cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; }), "Prefetch timed out");
    }
    Check(!prefetch_error.has_value(), "Prefetch failed");
    Check(!task.IsActive(), "Finished prefetch still active");
    Check(cache.UsageBytes() == 4096, "Prefetch did not persist expected 4096 bytes");
    Check(origin_hits.load() == 1, "Prefetch hit origin unexpectedly");

    // 2. Request via local proxy using a DIFFERENT URL token but SAME cache_key -> offline cache hit!
    MediaHttpSource ep1_new_token{"http://127.0.0.1:" + std::to_string(origin_port) + "/ep1.mp4?token=new",
                                  {{"X-Auth", "secret-drama-token"}},
                                  "shortdrama:ep1",
                                  "video/mp4"};
    const std::string proxy_url = InternalAccess::Cache(cache)->ResolvePlaybackUrl(ep1_new_token);
    std::atomic<bool> no_cancel{false};
    std::string received;
    std::string fetch_err;
    int status_code = 0;
    HttpFetchRequest proxy_req;
    proxy_req.url = proxy_url;
    proxy_req.range_start = 0;
    proxy_req.range_end = 2047;
    Check(PlatformHttpFetch(
              proxy_req, no_cancel,
              [&](const HttpFetchResponse& r) {
                status_code = r.status_code;
                return true;
              },
              [&](const std::uint8_t* bytes, std::size_t n) {
                received.append(reinterpret_cast<const char*>(bytes), n);
                return true;
              },
              fetch_err),
          "Proxy range fetch failed");
    Check(status_code == 206 && received == payload.substr(0, 2048), "Proxy did not return exact cached prefix bytes");
    Check(origin_hits.load() == 1, "Cached range read hit origin instead of serving from disk cache");

    // 3. Request spanning past prefetched prefix (0..8191) -> serves prefix from cache + streams tail & extends cache.
    received.clear();
    proxy_req.range_start = 0;
    proxy_req.range_end = 8191;
    Check(PlatformHttpFetch(
              proxy_req, no_cancel,
              [&](const HttpFetchResponse& r) {
                status_code = r.status_code;
                return true;
              },
              [&](const std::uint8_t* bytes, std::size_t n) {
                received.append(reinterpret_cast<const char*>(bytes), n);
                return true;
              },
              fetch_err),
          "Proxy extended range fetch failed");
    Check(status_code == 206 && received == payload, "Proxy did not assemble cached prefix + origin tail seamlessly");
    Check(cache.UsageBytes() == 8192, "Streaming through proxy did not extend disk cache to full 8192 bytes");

    // 4. Verify 302-redirected HLS playlist resolves relative segments against final_url and serves from cache.
    {
      std::mutex hls_mutex;
      std::condition_variable hls_cv;
      bool hls_done = false;
      std::optional<MediaError> hls_err;
      MediaHttpSource hls_http{"http://127.0.0.1:" + std::to_string(origin_port) + "/redirect-hls",
                               {{"X-Auth", "secret-drama-token"}},
                               "shortdrama:hls-redirect",
                               "application/x-mpegURL"};
      auto hls_task = cache.Prefetch(
          MediaSource(hls_http), {.max_bytes = 4096}, {}, [&](std::optional<MediaError> err) {
            std::lock_guard lock(hls_mutex);
            hls_err = std::move(err);
            hls_done = true;
            hls_cv.notify_all();
          });
      {
        std::unique_lock lock(hls_mutex);
        Check(hls_cv.wait_for(lock, std::chrono::seconds(5), [&] { return hls_done; }), "HLS prefetch timed out");
      }
      Check(!hls_err.has_value() && !hls_task.IsActive(), "302-redirected HLS prefetch failed");
      const int hits_after_prefetch = origin_hits.load();
      const std::string hls_proxy_url = InternalAccess::Cache(cache)->ResolvePlaybackUrl(hls_http);
      std::string rewritten_m3u8;
      HttpFetchRequest m3u8_req;
      m3u8_req.url = hls_proxy_url;
      Check(PlatformHttpFetch(
                m3u8_req, no_cancel,
                [&](const HttpFetchResponse& r) {
                  status_code = r.status_code;
                  return true;
                },
                [&](const std::uint8_t* bytes, std::size_t n) {
                  rewritten_m3u8.append(reinterpret_cast<const char*>(bytes), n);
                  return true;
                },
                fetch_err),
            "Proxied HLS playlist fetch failed");
      Check(status_code == 200 && origin_hits.load() == hits_after_prefetch,
            "Cached HLS playlist unexpectedly hit origin");
      const auto parsed_proxy = ParseHlsPlaylist(rewritten_m3u8, hls_proxy_url);
      Check(parsed_proxy.media_segment_urls.size() == 1, "Rewritten HLS playlist missing segment URL");
      std::string seg_bytes;
      HttpFetchRequest seg_req;
      seg_req.url = parsed_proxy.media_segment_urls[0];
      Check(PlatformHttpFetch(
                seg_req, no_cancel,
                [&](const HttpFetchResponse& r) {
                  status_code = r.status_code;
                  return true;
                },
                [&](const std::uint8_t* bytes, std::size_t n) {
                  seg_bytes.append(reinterpret_cast<const char*>(bytes), n);
                  return true;
                },
                fetch_err),
            "Proxied HLS segment fetch failed");
      Check(status_code == 200 && seg_bytes == "TSSEG0-REDIRECTED-PAYLOAD" &&
                origin_hits.load() == hits_after_prefetch,
            "Redirected HLS relative segment did not hit disk cache");
    }

    cache.Clear();
    Check(cache.UsageBytes() == 0, "MediaCache::Clear did not remove cached entries");
  } catch (...) {
    stop_origin.store(true);
    const int wake = ::socket(AF_INET, SOCK_STREAM, 0);
    if (wake >= 0) {
      ::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
      ::close(wake);
    }
    ::close(server_sock);
    if (origin_thread.joinable()) {
      origin_thread.join();
    }
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);
    throw;
  }

  stop_origin.store(true);
  const int wake = ::socket(AF_INET, SOCK_STREAM, 0);
  if (wake >= 0) {
    ::connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    ::close(wake);
  }
  ::close(server_sock);
  if (origin_thread.joinable()) {
    origin_thread.join();
  }
  std::error_code ec;
  std::filesystem::remove_all(cache_dir, ec);
}
#endif

} // namespace

int main() {
  try {
    TestSourceValidation();
    TestPlaybackLifecycleAndPolling();
    TestSeekLoopAndErrors();
    TestCacheStoreAndHlsParser();
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    TestMediaCachePrefetchAndProxyEndToEnd();
#endif
    Check(FitVideo({1920, 1080}, {100, 100}, {}).height == 56.25F, "Contain geometry is incorrect");
    Check(FitVideo({1920, 1080}, {100, 100}, {.fit = ImageFit::Fill}).width == 100, "Fill geometry is incorrect");
    std::cout << "MediaPlayer v2 & MediaCache contract tests passed (" << assertions << " checks)\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
