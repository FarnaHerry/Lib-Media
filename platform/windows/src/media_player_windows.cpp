#include <huxerui/windows/external_texture.h>
#include <huxerui/windows/platform_registry.h>
#include <huxerui/window.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <wrl.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>

#include "cache/backend.h"
#include "media_player_windows.h"
#include "player/state.h"

namespace huxerui::media::detail {

namespace {

using Microsoft::WRL::ComPtr;
constexpr UINT media_message = WM_APP + 147;
constexpr UINT_PTR frame_timer_id = 1;
constexpr wchar_t dispatch_class[] = L"HuxerUI.MediaPlayer.Dispatch";

std::wstring Wide(const std::string& text) {
  const int length =
      MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (!length && !text.empty()) {
    throw std::invalid_argument("HuxerUI media source contains invalid UTF-8");
  }
  std::wstring result(length, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), length);
  return result;
}

void Require(HRESULT result) {
  if (FAILED(result)) {
    throw result;
  }
}

struct CallbackTarget {
  std::atomic<HWND> window{nullptr};
};

class EngineNotify final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          IMFMediaEngineNotify> {
public:
  std::shared_ptr<CallbackTarget> target;
  std::uint64_t cookie = 0;

  HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR parameter, DWORD) override {
    if (event == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) {
      SetEvent(reinterpret_cast<HANDLE>(parameter));
      return S_OK;
    }
    if (auto window = target->window.load()) {
      PostMessageW(window, media_message, static_cast<WPARAM>(cookie), static_cast<LPARAM>(event));
    }
    return S_OK;
  }
};

class WindowsPlayer final : public PlayerBackend, public std::enable_shared_from_this<WindowsPlayer> {
public:
  explicit WindowsPlayer(MediaPlayerOptions options);

  ~WindowsPlayer() override;

  void Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) override;

  void Clear() noexcept override;

  void Play() override;

  void Pause() override;

  void Seek(MediaTime position, MediaSeekMode mode, std::uint64_t seek_id) override;

  void SetVolume(double volume, bool muted) override;

  void SetPlaybackRate(double rate) override;

  void SetAudioPolicy(MediaAudioPolicy policy) override;

  void Poll() override;

  std::shared_ptr<ExternalTexture> Texture() override;

  void OnEvent(DWORD event);

  void PumpFrame(bool force);

  HWND dispatch_window = nullptr;
  std::uint64_t cookie = 0;

private:
  void EnsureEngine();

  void UpdateFrameTimer();

  void Error(HRESULT result, MediaErrorCode code, bool fatal, const char* operation = "media operation");

  void Send(PlayerEventKind kind, std::uint64_t seek_id = 0);

  PlayerSnapshot Snapshot();

  MediaPlayerOptions options_;
  std::shared_ptr<CallbackTarget> callback_target_ = std::make_shared<CallbackTarget>();
  std::optional<MediaSource> source_;
  std::uint64_t generation_ = 0;
  std::uint64_t seek_id_ = 0;
  MediaTime pending_start_position_{};
  bool started_ = false;
  bool com_initialized_ = false;
  bool ready_ = false;
  bool first_frame_ = false;
  bool play_intent_ = false;
  bool seeking_ = false;
  bool initial_seek_pending_ = false;
  bool buffering_ = false;
  bool output_failed_ = false;
  bool frame_timer_running_ = false;
  double volume_ = 1.0;
  double rate_ = 1.0;
  bool muted_ = false;
  MediaAudioPolicy audio_policy_ = MediaAudioPolicy::ExclusiveWhenAudible;
  ComPtr<IMFMediaEngine> engine_;
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IMFDXGIDeviceManager> manager_;
  ComPtr<ID3D11Texture2D> staging_surface_;
  UINT surface_width_ = 0;
  UINT surface_height_ = 0;
  std::shared_ptr<windows::D3D11Texture> texture_;
};

LRESULT CALLBACK DispatchProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* player = reinterpret_cast<WindowsPlayer*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    player = static_cast<WindowsPlayer*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(player));
  }
  if (message == media_message && player && player->cookie == wparam) {
    player->OnEvent(static_cast<DWORD>(lparam));
    return 0;
  }
  if (message == WM_TIMER && wparam == frame_timer_id && player) {
    player->PumpFrame(false);
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

void RegisterWindows() {
  static std::once_flag registration;
  std::call_once(registration, [] {
    WNDCLASSW dispatch{};
    dispatch.hInstance = GetModuleHandleW(nullptr);
    dispatch.lpfnWndProc = DispatchProcedure;
    dispatch.lpszClassName = dispatch_class;
    if (!RegisterClassW(&dispatch) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      throw std::runtime_error("HuxerUI media dispatch registration failed");
    }
  });
}

WindowsPlayer::WindowsPlayer(MediaPlayerOptions options)
    : options_(std::move(options)), audio_policy_(options_.audio_policy) {
  RegisterWindows();
  dispatch_window =
      CreateWindowExW(0, dispatch_class, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
  if (!dispatch_window) {
    throw std::runtime_error("HuxerUI media dispatch window creation failed");
  }
  callback_target_->window = dispatch_window;
}

WindowsPlayer::~WindowsPlayer() {
  callback_target_->window = nullptr;
  Clear();
  if (engine_) {
    engine_->Shutdown();
    engine_.Reset();
  }
  staging_surface_.Reset();
  DestroyWindow(dispatch_window);
  if (started_) {
    MFShutdown();
  }
  if (com_initialized_) {
    CoUninitialize();
  }
}

void WindowsPlayer::EnsureEngine() {
  if (engine_) {
    return;
  }
  if (!started_) {
    if (!com_initialized_) {
      HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
      if (result != RPC_E_CHANGED_MODE) {
        Require(result);
        com_initialized_ = true;
      }
    }
    Require(MFStartup(MF_VERSION));
    started_ = true;
  }
  if (!device_) {
    Require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                              D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                              D3D11_SDK_VERSION, &device_, nullptr, &context_));
    ComPtr<ID3D10Multithread> multithread;
    Require(device_.As(&multithread));
    multithread->SetMultithreadProtected(TRUE);
    UINT token = 0;
    Require(MFCreateDXGIDeviceManager(&token, &manager_));
    Require(manager_->ResetDevice(device_.Get(), token));
  }
  static std::atomic<std::uint64_t> next_cookie{1};
  cookie = next_cookie++;
  ComPtr<IMFAttributes> attributes;
  Require(MFCreateAttributes(&attributes, 3));
  auto notify = Microsoft::WRL::Make<EngineNotify>();
  notify->target = callback_target_;
  notify->cookie = cookie;
  Require(attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get()));
  Require(attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager_.Get()));
  Require(attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM));
  ComPtr<IMFMediaEngineClassFactory> factory;
  Require(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
  Require(factory->CreateInstance(0, attributes.Get(), &engine_));
  Require(engine_->SetVolume(volume_));
  Require(engine_->SetMuted(muted_));
  Require(engine_->SetDefaultPlaybackRate(rate_));
}

void WindowsPlayer::Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) {
  generation_ = generation;
  source_ = source;
  pending_start_position_ = options.start_position;
  ready_ = false;
  first_frame_ = false;
  play_intent_ = false;
  seeking_ = false;
  initial_seek_pending_ = false;
  buffering_ = false;
  seek_id_ = 0;
  output_failed_ = false;
  UpdateFrameTimer();

  try {
    std::string location;
    const auto& input = InternalAccess::Source(source);
    if (const auto* http = std::get_if<MediaHttpSource>(&input)) {
      if (options.use_cache && options_.cache && options_.cache->IsValid()) {
        location = InternalAccess::Cache(*options_.cache)->ResolvePlaybackUrl(*http);
      } else if (!http->headers.empty()) {
        Error(E_NOTIMPL, MediaErrorCode::Unsupported, true);
        return;
      } else {
        location = http->url;
      }
    } else {
      std::optional<File> file;
      if (const auto* local = std::get_if<File>(&input)) {
        file = *local;
      } else {
        file = std::get<FileReference>(input).AsFile();
      }
      if (!file) {
        Error(E_NOTIMPL, MediaErrorCode::Unsupported, true);
        return;
      }
      location = file->ToUri().ToString();
    }
    EnsureEngine();
    engine_->Pause();
    const auto wide = Wide(location);
    BSTR url = SysAllocStringLen(wide.data(), static_cast<UINT>(wide.size()));
    if (!url) {
      Error(E_OUTOFMEMORY, MediaErrorCode::Output, true);
      return;
    }
    const HRESULT result = engine_->SetSource(url);
    SysFreeString(url);
    Require(result);
    Require(engine_->Load());
  } catch (HRESULT result) {
    Error(result, MediaErrorCode::Output, true);
  } catch (const std::exception&) {
    Error(E_INVALIDARG, MediaErrorCode::InvalidSource, true);
  }
}

void WindowsPlayer::Clear() noexcept {
  ready_ = false;
  first_frame_ = false;
  play_intent_ = false;
  seeking_ = false;
  initial_seek_pending_ = false;
  buffering_ = false;
  seek_id_ = 0;
  output_failed_ = false;
  pending_start_position_ = MediaTime{};
  UpdateFrameTimer();
  if (engine_) {
    engine_->Pause();
    engine_->SetSource(nullptr);
  }
  source_.reset();
  if (texture_) {
    texture_->Finish();
    texture_.reset();
  }
}

void WindowsPlayer::UpdateFrameTimer() {
  const bool need = engine_ && ready_ && engine_->HasVideo() && (play_intent_ || seeking_ || !first_frame_);
  if (need == frame_timer_running_) {
    return;
  }
  if (need) {
    SetTimer(dispatch_window, frame_timer_id, 16, nullptr);
    frame_timer_running_ = true;
  } else {
    KillTimer(dispatch_window, frame_timer_id);
    frame_timer_running_ = false;
  }
}

void WindowsPlayer::Error(HRESULT result, MediaErrorCode code, bool fatal, const char* operation) {
  if (!emit) {
    return;
  }
  if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
    code = MediaErrorCode::NotFound;
  }
  if (result == E_ACCESSDENIED) {
    code = MediaErrorCode::PermissionDenied;
  }
  if (result == MF_E_UNSUPPORTED_BYTESTREAM_TYPE) {
    code = MediaErrorCode::Unsupported;
  }
  std::ostringstream platform_code;
  platform_code << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
                << static_cast<std::uint32_t>(result);
  emit({.generation = generation_,
        .kind = PlayerEventKind::Error,
        .seek_id = seek_id_,
        .error = {code, std::string("HuxerUI Windows ") + operation + " failed", platform_code.str(), fatal}});
}

PlayerSnapshot WindowsPlayer::Snapshot() {
  PlayerSnapshot result;
  if (!engine_) {
    return result;
  }
  const double position = engine_->GetCurrentTime();
  const double duration = engine_->GetDuration();
  if (std::isfinite(position) && position >= 0) {
    result.progress.position = MediaTime(position);
  }
  result.progress.sampled_at = std::chrono::steady_clock::now();
  if (std::isfinite(duration) && duration >= 0) {
    result.progress.duration = MediaTime(duration);
  }
  ComPtr<IMFMediaTimeRange> buffered;
  if (SUCCEEDED(engine_->GetBuffered(&buffered)) && buffered) {
    result.progress.buffered_ranges.emplace();
    for (DWORD index = 0; index < buffered->GetLength(); ++index) {
      double start = 0, end = 0;
      if (SUCCEEDED(buffered->GetStart(index, &start)) && SUCCEEDED(buffered->GetEnd(index, &end))) {
        result.progress.buffered_ranges->push_back({MediaTime(start), MediaTime(end)});
      }
    }
  }
  ComPtr<IMFMediaTimeRange> seekable;
  if (ready_ && SUCCEEDED(engine_->GetSeekable(&seekable))) {
    result.seekability = seekable && seekable->GetLength() && result.progress.duration ? MediaSeekability::Seekable
                                                                                       : MediaSeekability::NotSeekable;
  }
  if (ready_) {
    result.has_audio = engine_->HasAudio() != FALSE;
    result.has_video = engine_->HasVideo() != FALSE;
    DWORD width = 0, height = 0;
    if (SUCCEEDED(engine_->GetNativeVideoSize(&width, &height)) && width && height) {
      result.video_size = Size{static_cast<float>(width), static_cast<float>(height)};
    }
  }
  result.buffering = buffering_;
  return result;
}

void WindowsPlayer::Send(PlayerEventKind kind, std::uint64_t seek_id) {
  if (emit) {
    emit({.generation = generation_, .kind = kind, .snapshot = Snapshot(), .seek_id = seek_id});
  }
}

void WindowsPlayer::OnEvent(DWORD event) {
  if (!engine_ || !source_) {
    return;
  }
  switch (event) {
  case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
    if (pending_start_position_.count() > 0.0 && !initial_seek_pending_) {
      initial_seek_pending_ = true;
      double target = pending_start_position_.count();
      const double dur = engine_->GetDuration();
      if (std::isfinite(dur) && dur >= 0.0) {
        target = std::min(target, dur);
      }
      if (SUCCEEDED(engine_->SetCurrentTime(target))) {
        return;
      }
      initial_seek_pending_ = false;
      pending_start_position_ = MediaTime{};
    }
    ready_ = true;
    Send(PlayerEventKind::Ready);
    UpdateFrameTimer();
    PumpFrame(true);
    break;
  case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY:
  case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:
    PumpFrame(true);
    break;
  case MF_MEDIA_ENGINE_EVENT_PLAYING:
    buffering_ = false;
    UpdateFrameTimer();
    Send(PlayerEventKind::Playing);
    break;
  case MF_MEDIA_ENGINE_EVENT_PAUSE:
    UpdateFrameTimer();
    Send(PlayerEventKind::Paused);
    break;
  case MF_MEDIA_ENGINE_EVENT_WAITING:
    buffering_ = true;
    Send(PlayerEventKind::Update);
    break;
  case MF_MEDIA_ENGINE_EVENT_CANPLAY:
    buffering_ = false;
    PumpFrame(false);
    Send(PlayerEventKind::Update);
    break;
  case MF_MEDIA_ENGINE_EVENT_SEEKED: {
    if (initial_seek_pending_) {
      initial_seek_pending_ = false;
      pending_start_position_ = MediaTime{};
      ready_ = true;
      Send(PlayerEventKind::Ready);
      UpdateFrameTimer();
      PumpFrame(true);
      break;
    }
    seeking_ = false;
    PumpFrame(true);
    UpdateFrameTimer();
    const auto seek_id = std::exchange(seek_id_, 0);
    if (seek_id) {
      Send(PlayerEventKind::Seeked, seek_id);
    }
    break;
  }
  case MF_MEDIA_ENGINE_EVENT_ENDED:
    play_intent_ = false;
    UpdateFrameTimer();
    Send(PlayerEventKind::Ended);
    break;
  case MF_MEDIA_ENGINE_EVENT_ERROR: {
    ComPtr<IMFMediaError> error;
    engine_->GetError(&error);
    MediaErrorCode code = MediaErrorCode::Unknown;
    if (error) {
      switch (error->GetErrorCode()) {
      case MF_MEDIA_ENGINE_ERR_NETWORK:
        code = MediaErrorCode::Network;
        break;
      case MF_MEDIA_ENGINE_ERR_DECODE:
        code = MediaErrorCode::Decode;
        break;
      case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED:
        code = MediaErrorCode::Unsupported;
        break;
      }
    }
    Error(error ? error->GetExtendedErrorCode() : E_FAIL, code, true);
    break;
  }
  default:
    break;
  }
}

void WindowsPlayer::Play() {
  play_intent_ = true;
  if (engine_ && ready_ && !initial_seek_pending_) {
    engine_->SetDefaultPlaybackRate(rate_);
    const auto result = engine_->Play();
    if (SUCCEEDED(result)) {
      engine_->SetPlaybackRate(rate_);
      UpdateFrameTimer();
    } else {
      Error(result, MediaErrorCode::PlaybackNotAllowed, false);
    }
  }
}

void WindowsPlayer::Pause() {
  play_intent_ = false;
  if (engine_) {
    const auto result = engine_->Pause();
    UpdateFrameTimer();
    if (FAILED(result)) {
      Error(result, MediaErrorCode::Output, false);
    }
  }
}

void WindowsPlayer::Seek(MediaTime position, MediaSeekMode, std::uint64_t seek_id) {
  seek_id_ = seek_id;
  seeking_ = true;
  UpdateFrameTimer();
  if (engine_) {
    const auto result = engine_->SetCurrentTime(position.count());
    if (FAILED(result)) {
      seeking_ = false;
      Error(result, MediaErrorCode::SeekFailed, false);
    }
  }
}

void WindowsPlayer::SetVolume(double volume, bool muted) {
  volume_ = volume;
  muted_ = muted;
  if (engine_) {
    auto result = engine_->SetVolume(volume);
    if (SUCCEEDED(result)) {
      result = engine_->SetMuted(muted);
    }
    if (FAILED(result)) {
      Error(result, MediaErrorCode::Output, false);
    }
  }
}

void WindowsPlayer::SetPlaybackRate(double rate) {
  rate_ = rate;
  if (!engine_) {
    return;
  }
  engine_->SetDefaultPlaybackRate(rate_);
  if (play_intent_ && ready_) {
    engine_->SetPlaybackRate(rate_);
  }
}

void WindowsPlayer::SetAudioPolicy(MediaAudioPolicy policy) {
  audio_policy_ = policy;
}

void WindowsPlayer::Poll() {
  if (ready_) {
    Send(PlayerEventKind::Update);
  }
}

std::shared_ptr<ExternalTexture> WindowsPlayer::Texture() {
  return texture_;
}

void WindowsPlayer::PumpFrame(bool force) {
  if (!engine_ || !ready_ || !engine_->HasVideo() || output_failed_) {
    return;
  }
  if (engine_->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) {
    return;
  }
  LONGLONG presentation = 0;
  const HRESULT tick = engine_->OnVideoStreamTick(&presentation);
  if (tick != S_OK && !force && first_frame_) {
    return;
  }
  const char* operation = "video output setup";
  try {
    DWORD width = 0, height = 0;
    Require(engine_->GetNativeVideoSize(&width, &height));
    if (!width || !height) {
      return;
    }
    if (!staging_surface_ || surface_width_ != width || surface_height_ != height) {
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = width;
      desc.Height = height;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      staging_surface_.Reset();
      Require(device_->CreateTexture2D(&desc, nullptr, &staging_surface_));
      surface_width_ = width;
      surface_height_ = height;
    }
    const MFVideoNormalizedRect full_src{0.0F, 0.0F, 1.0F, 1.0F};
    const RECT full_dst{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    const MFARGB black{0, 0, 0, 255};
    operation = "TransferVideoFrame";
    Require(engine_->TransferVideoFrame(staging_surface_.Get(), &full_src, &full_dst, &black));

    const Size size{static_cast<float>(width), static_cast<float>(height)};
    const bool recreated = !texture_ || texture_->IntrinsicSize() != size;
    if (recreated) {
      if (texture_) {
        texture_->Finish();
      }
      texture_ = std::make_shared<windows::D3D11Texture>(size);
    }
    operation = "D3D11Texture::Publish";
    texture_->Publish({staging_surface_.Get(), windows::D3D11Texture::Alpha::Opaque});
    if (!first_frame_) {
      first_frame_ = true;
      Send(PlayerEventKind::FirstFrame);
      UpdateFrameTimer();
    } else if (recreated) {
      Send(PlayerEventKind::Update);
    }
  } catch (HRESULT result) {
    output_failed_ = true;
    Error(result, MediaErrorCode::Output, true, operation);
  } catch (const std::exception&) {
    output_failed_ = true;
    Error(E_FAIL, MediaErrorCode::Output, true, operation);
  }
}

} // namespace

std::shared_ptr<PlayerBackend> CreateWindowsPlayer(MediaPlayerOptions options) {
  return std::make_shared<WindowsPlayer>(std::move(options));
}

void InstallPlatform(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<PlayerBackend>, MediaPlayerOptions>(
      player_type, [](Runtime&, const MediaPlayerOptions& options) -> std::shared_ptr<PlayerBackend> {
        return CreateWindowsPlayer(options);
      });
}

} // namespace huxerui::media::detail
