#include <huxerui/huxerui.h>
#include <huxerui/windows/external_texture.h>

#include "media_player_windows.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace huxerui;
using namespace huxerui::media;
using namespace huxerui::media::detail;

namespace {

constexpr int kSkipReturnCode = 77;
constexpr UINT kStarveRenderMessage = WM_APP + 201;
constexpr UINT_PTR kCanaryTimerId = 1;
constexpr wchar_t kStarveWindowClass[] = L"HuxerUI.MediaPlayer.StarveTest";

struct MissingHardware final : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void Check(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void RequireHardwareD3D11Video() {
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  const HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                           nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
  if (FAILED(result)) {
    throw MissingHardware("Hardware D3D11 video device is unavailable");
  }
}

void Geometry() {
  const auto regression = FitWindowsVideo({1560, 1124}, {2500, 390}, {});
  Check(regression.has_value(), "Regression rectangle missing");
  Check(regression->source.left == 0 && regression->source.top == 0 && regression->source.right == 1 &&
            regression->source.bottom == 1,
        "Contain introduced cropping at fractional pixel boundaries");
  Check(regression->destination.left == 979 && regression->destination.right == 1521,
        "Destination did not round the fractional letterbox symmetrically");
  const std::array fits{ImageFit::Contain, ImageFit::Cover, ImageFit::Fill, ImageFit::None, ImageFit::ScaleDown};
  const std::array horizontal{HorizontalAlignment::Start, HorizontalAlignment::Center, HorizontalAlignment::End};
  const std::array vertical{VerticalAlignment::Start, VerticalAlignment::Center, VerticalAlignment::End};
  const std::array sizes{Size{2500, 390}, Size{390, 2500}, Size{681, 391}, Size{1920, 1080}, Size{1, 1}};
  for (auto fit : fits) {
    for (auto x : horizontal) {
      for (auto y : vertical) {
        for (auto bounds : sizes) {
          const auto rect = FitWindowsVideo({1560, 1124}, bounds, {fit, x, y});
          Check(rect.has_value(), "Valid video rectangle unexpectedly empty");
          const auto& s = rect->source;
          const auto& d = rect->destination;
          Check(s.left >= 0 && s.top >= 0 && s.right <= 1 && s.bottom <= 1 && s.left < s.right && s.top < s.bottom,
                "Source rectangle escaped normalized bounds");
          Check(d.left >= 0 && d.top >= 0 && d.right <= bounds.width && d.bottom <= bounds.height && d.left < d.right &&
                    d.top < d.bottom,
                "Destination rectangle escaped output bounds");
        }
      }
    }
  }
  const auto cover = FitWindowsVideo({200, 100}, {100, 100}, {.fit = ImageFit::Cover});
  Check(cover && cover->source.left == 0.25F && cover->source.right == 0.75F,
        "Cover no longer crops the centered source");
  Check(!FitWindowsVideo({0, 100}, {100, 100}, {}), "Empty video accepted");
  Check(!FitWindowsVideo({100, 100}, {0, 100}, {}), "Empty output accepted");
  std::cout << "Windows video geometry regression passed (225 fit/alignment/size combinations)\n";
}

void Playback(const std::filesystem::path& file) {
  Check(std::filesystem::is_regular_file(file), "Video file does not exist");
  RequireHardwareD3D11Video();
  std::deque<std::function<void()>> queue;
  auto state =
      std::make_shared<PlayerImpl>([&](std::function<void()> callback) { queue.push_back(std::move(callback)); });
  auto player = InternalAccess::WrapPlayer(state);
  try {
    state->Attach(CreateWindowsPlayer());
    bool failed = false;
    bool ended = false;
    bool first_frame = false;
    std::uint64_t first_revision = 0;
    std::uint64_t max_revision = 0;
    auto err_sub = player.SubscribeError([&](const MediaError& error) {
      std::cerr << error.message << " (" << error.platform_code << ")\n";
      failed = true;
    });
    auto ended_sub = player.SubscribeEnded([&] { ended = true; });
    auto first_sub = player.SubscribeFirstFrame([&] {
      first_frame = true;
      if (auto texture = player.VideoTexture()) {
        first_revision = texture->Revision();
        max_revision = std::max(max_revision, first_revision);
      }
    });
    Check(player.SetMuted(true) && player.Prepare(MediaSource(File(file.u8string()))) && player.Play(),
          "Video playback commands rejected");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    while (!ended && !failed && std::chrono::steady_clock::now() < deadline) {
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }
      while (!queue.empty()) {
        auto callback = std::move(queue.front());
        queue.pop_front();
        callback();
      }
      if (auto texture = player.VideoTexture()) {
        max_revision = std::max(max_revision, texture->Revision());
      }
      state->Poll();
      MsgWaitForMultipleObjectsEx(0, nullptr, 16, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    const auto texture = player.VideoTexture();
    if (texture) {
      max_revision = std::max(max_revision, texture->Revision());
    }
    Check(!failed && ended && first_frame && player.Status().has_video == true && texture != nullptr,
          "Platform video playback did not publish an ExternalTexture frame and finish naturally");
    Check(max_revision >= first_revision + 20,
          "Platform video playback did not continue publishing video frames after the first frame");
    state->Detach();
    std::cout << "Windows ExternalTexture video playback and natural end passed (revisions " << first_revision
              << " -> " << max_revision << ")\n";
  } catch (...) {
    state->Detach();
    throw;
  }
}

struct StarvationState {
  bool starving = true;
  std::uint64_t render_messages = 0;
  std::uint64_t canary_timer_hits = 0;
};

LRESULT CALLBACK StarveWndProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = reinterpret_cast<StarvationState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    state = static_cast<StarvationState*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
  }
  if (message == kStarveRenderMessage && state) {
    ++state->render_messages;
    if (state->starving) {
      // Mimic Win32UiWindow's continuous kRenderMessage <-> WM_PAINT posted-message loop without blocking the UI thread.
      PostMessageW(window, kStarveRenderMessage, 0, 0);
      SwitchToThread();
    }
    return 0;
  }
  if (message == WM_TIMER && wparam == kCanaryTimerId && state) {
    ++state->canary_timer_hits;
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

void PlaybackUnderMessageStarvation(const std::filesystem::path& file) {
  Check(std::filesystem::is_regular_file(file), "Video file does not exist");
  RequireHardwareD3D11Video();
  WNDCLASSW cls{};
  cls.hInstance = GetModuleHandleW(nullptr);
  cls.lpfnWndProc = StarveWndProc;
  cls.lpszClassName = kStarveWindowClass;
  Check(RegisterClassW(&cls) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS,
        "Starvation test window class registration failed");

  StarvationState starve;
  HWND starve_window = CreateWindowExW(0, kStarveWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                       GetModuleHandleW(nullptr), &starve);
  Check(starve_window != nullptr, "Starvation test window creation failed");

  std::deque<std::function<void()>> queue;
  auto state =
      std::make_shared<PlayerImpl>([&](std::function<void()> callback) { queue.push_back(std::move(callback)); });
  auto player = InternalAccess::WrapPlayer(state);
  try {
    state->Attach(CreateWindowsPlayer());
    bool failed = false;
    bool ended = false;
    bool first_frame = false;
    std::uint64_t first_revision = 0;
    std::uint64_t max_revision = 0;
    auto err_sub = player.SubscribeError([&](const MediaError& error) {
      std::cerr << error.message << " (" << error.platform_code << ")\n";
      failed = true;
    });
    auto ended_sub = player.SubscribeEnded([&] { ended = true; });
    auto first_sub = player.SubscribeFirstFrame([&] {
      first_frame = true;
      if (auto texture = player.VideoTexture()) {
        first_revision = texture->Revision();
        max_revision = std::max(max_revision, first_revision);
      }
    });
    Check(player.SetMuted(true) && player.Prepare(MediaSource(File(file.u8string()))) && player.Play(),
          "Video playback commands rejected under starvation test");

    Check(SetTimer(starve_window, kCanaryTimerId, 16, nullptr) != 0, "Canary WM_TIMER registration failed");
    Check(PostMessageW(starve_window, kStarveRenderMessage, 0, 0) != 0, "Initial starvation message failed");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    auto next_poll = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    while (!ended && !failed && std::chrono::steady_clock::now() < deadline) {
      MSG message;
      if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
      }
      while (!queue.empty()) {
        auto callback = std::move(queue.front());
        queue.pop_front();
        callback();
      }
      if (auto texture = player.VideoTexture()) {
        max_revision = std::max(max_revision, texture->Revision());
      }
      const auto now = std::chrono::steady_clock::now();
      if (now >= next_poll) {
        state->Poll();
        next_poll = now + std::chrono::milliseconds(250);
      }
    }
    starve.starving = false;
    KillTimer(starve_window, kCanaryTimerId);
    DestroyWindow(starve_window);
    starve_window = nullptr;

    const auto texture = player.VideoTexture();
    if (texture) {
      max_revision = std::max(max_revision, texture->Revision());
    }
    Check(starve.render_messages >= 100 && starve.canary_timer_hits == 0,
          "Starvation harness did not starve WM_TIMER as expected");
    Check(!failed && ended && first_frame && player.Status().has_video == true && texture != nullptr,
          "Video playback failed under continuous posted-message starvation");
    Check(max_revision >= first_revision + 20,
          "VideoTexture::Revision() froze while WM_TIMER was starved by continuous posted messages");
    state->Detach();
    std::cout << "Windows WM_TIMER starvation regression passed (render_messages=" << starve.render_messages
              << ", canary_wm_timer_hits=" << starve.canary_timer_hits << ", revisions=" << first_revision << " -> "
              << max_revision << ")\n";
  } catch (...) {
    starve.starving = false;
    if (starve_window) {
      KillTimer(starve_window, kCanaryTimerId);
      DestroyWindow(starve_window);
    }
    state->Detach();
    throw;
  }
}

struct UiStarvationSession {
  std::filesystem::path video_path;
  std::atomic<std::uint64_t> ui_frames{0};
  std::atomic<bool> first_frame{false};
  std::atomic<bool> ended{false};
  std::atomic<bool> failed{false};
  std::atomic<bool> acquired_frame{false};
  std::atomic<std::uint64_t> first_revision{0};
  std::atomic<std::uint64_t> max_revision{0};
  std::atomic<double> max_position{0.0};
  std::string error_message;
};

UiStarvationSession g_ui_session;

struct ContinuousFrameModifier {
  class Extension;
  bool operator==(const ContinuousFrameModifier&) const = default;
};

class ContinuousFrameModifier::Extension final : public NodeExtension {
public:
  Extension(ViewNode&, const ContinuousFrameModifier&) {}
  void Update(ViewNode&, const ContinuousFrameModifier&) {}
  FrameResult OnFrame(ViewNode&, const FrameInfo&) override {
    g_ui_session.ui_frames.fetch_add(1, std::memory_order_relaxed);
    return {.needs_frame = true};
  }
};

void RecordUiTexture(const MediaPlayer& player) {
  if (auto texture = player.VideoTexture()) {
    const auto rev = texture->Revision();
    auto current = g_ui_session.max_revision.load(std::memory_order_relaxed);
    while (rev > current && !g_ui_session.max_revision.compare_exchange_weak(current, rev)) {}
    if (auto d3d = std::dynamic_pointer_cast<windows::D3D11Texture>(texture); d3d && d3d->AcquireFrame()) {
      g_ui_session.acquired_frame.store(true, std::memory_order_relaxed);
    }
  }
}

void RecordUiPosition(double position) {
  auto current = g_ui_session.max_position.load(std::memory_order_relaxed);
  while (position > current && !g_ui_session.max_position.compare_exchange_weak(current, position)) {}
}

View UiStarvationApp() {
  auto player = UseMediaPlayer();
  auto tasks = UseTaskScope();
  auto app = UseApplication();

  player.OnFirstFrame([player] {
    g_ui_session.first_frame.store(true);
    if (auto texture = player.VideoTexture()) {
      const auto rev = texture->Revision();
      g_ui_session.first_revision.store(rev);
      RecordUiTexture(player);
    }
  });
  player.OnProgress([player](const MediaPlaybackProgress& progress) {
    RecordUiPosition(progress.position.count());
    RecordUiTexture(player);
  });
  player.OnError([app](const MediaError& error) {
    g_ui_session.error_message = error.message + " (" + error.platform_code + ")";
    g_ui_session.failed.store(true);
    app.Quit();
  });
  player.OnEnded([player, app] {
    RecordUiTexture(player);
    g_ui_session.ended.store(true);
    app.Quit();
  });

  Lifecycle([player, tasks, app] {
    if (!player.SetMuted(true) || !player.Prepare(MediaSource(File(g_ui_session.video_path.u8string()))) ||
        !player.Play()) {
      g_ui_session.error_message = "Failed to start UI starvation playback";
      g_ui_session.failed.store(true);
      app.Quit();
    } else {
      tasks.Launch([player, app]() -> Task<void> {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
          co_await Delay(std::chrono::milliseconds(100));
          RecordUiTexture(player);
          RecordUiPosition(player.Progress().position.count());
          if (g_ui_session.max_position.load() >= 1.8) {
            app.Quit();
            co_return;
          }
        }
        app.Quit();
      });
    }
    return [] {};
  });

  return Stack {
    VideoSurface(player).With(Frame{.width = 320.0F, .height = 240.0F}),
    Spacer().With(Frame{.width = 16.0F, .height = 16.0F}, ContinuousFrameModifier{}),
  };
}

const Application g_ui_application{
    UiStarvationApp,
    {
        .window = {.title = "HuxerUI MediaPlayer Win32 Starvation Regression", .initial_size = {360.0F, 280.0F}},
        .show_debug_overlay = false,
        .application_hooks = {huxerui::media::Install},
    },
};

void PlaybackWithContinuousUiAnimation(const std::filesystem::path& file) {
  Check(std::filesystem::is_regular_file(file), "Video file does not exist");
  RequireHardwareD3D11Video();
  g_ui_session.video_path = file;
  g_ui_session.ui_frames.store(0);
  g_ui_session.first_frame.store(false);
  g_ui_session.ended.store(false);
  g_ui_session.failed.store(false);
  g_ui_session.acquired_frame.store(false);
  g_ui_session.first_revision.store(0);
  g_ui_session.max_revision.store(0);
  g_ui_session.max_position.store(0.0);
  g_ui_session.error_message.clear();

  const int rc = RunApplication();
  Check(rc == 0, "Win32 UI application exited with non-zero status");
  Check(!g_ui_session.failed.load(),
        g_ui_session.error_message.empty() ? "UI playback reported an error" : g_ui_session.error_message.c_str());
  Check(g_ui_session.ui_frames.load() >= 20, "Continuous NodeExtension::OnFrame animation did not run");
  Check(g_ui_session.first_frame.load() && g_ui_session.acquired_frame.load(),
        "VideoSurface did not render and acquire an ExternalTexture frame");
  Check(g_ui_session.max_position.load() >= 1.2 || g_ui_session.ended.load(),
        "Playback timeline did not advance during UI animation");
  const auto first_rev = g_ui_session.first_revision.load();
  const auto max_rev = g_ui_session.max_revision.load();
  Check(max_rev >= first_rev + 15,
        "VideoTexture::Revision() froze during continuous NodeExtension needs_frame=true UI animation");
  std::cout << "Windows continuous UI animation playback regression passed (ui_frames=" << g_ui_session.ui_frames.load()
            << ", max_pos=" << g_ui_session.max_position.load() << ", revisions=" << first_rev << " -> " << max_rev
            << ")\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
  try {
    if (argc > 2 && std::wstring_view(argv[1]) == L"--ui-animation") {
      PlaybackWithContinuousUiAnimation(std::filesystem::path(argv[2]));
      return 0;
    }
    Geometry();
    if (argc > 1) {
      const auto file = std::filesystem::path(argv[1]);
      Playback(file);
      PlaybackUnderMessageStarvation(file);
    }
    return 0;
  } catch (const MissingHardware& skipped) {
    std::cout << "Skipped: " << skipped.what() << '\n';
    return kSkipReturnCode;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
