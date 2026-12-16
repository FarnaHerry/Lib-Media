#include <emscripten/bind.h>
#include <huxerui/web/external_texture.h>
#include <huxerui/web/platform_registry.h>

#include "player/channel_player.h"
#include "player/state.h"

#include <unordered_map>

namespace huxerui::media::detail {

namespace {

using emscripten::val;

class WebPlayer;

std::unordered_map<std::uint64_t, std::weak_ptr<WebPlayer>> g_web_players;

class WebPlayer final : public ChannelPlayer {
public:
  WebPlayer(PlatformChannel channel, val holder, MediaPlayerOptions options)
      : ChannelPlayer(std::move(channel), std::move(options)), holder_(std::move(holder)) {}

  ~WebPlayer() override {
    g_web_players.erase(Identity());
    if (texture_) {
      texture_->Finish();
      texture_.reset();
    }
  }

  void RegisterAndConnect() {
    g_web_players[Identity()] = std::static_pointer_cast<WebPlayer>(shared_from_this());
    val bridge = val::module_property("huxeruiMediaWebPublishFrame");
    if (!bridge.isUndefined()) {
      const double id = static_cast<double>(Identity());
      val callback = val::global("Function").new_(
          std::string("id"), std::string("fn"),
          std::string("return function(frame, w, h) { fn(id, frame, w, h); };"))(id, bridge);
      holder_["instance"].call<void>("setFrameSink", callback);
    }
    Connect();
  }

  void Play() override {
    holder_["instance"].call<void>("playNow");
  }

  void Pause() override {
    holder_["instance"].call<void>("pauseNow");
  }

  void Clear() noexcept override {
    if (texture_) {
      texture_->Finish();
      texture_.reset();
    }
    ChannelPlayer::Clear();
  }

  std::shared_ptr<ExternalTexture> Texture() override {
    return texture_;
  }

  void PublishFrame(const val& video_frame, double width, double height) {
    if (width <= 0.0 || height <= 0.0) {
      return;
    }
    const Size size{static_cast<float>(width), static_cast<float>(height)};
    if (!texture_ || texture_->IntrinsicSize() != size) {
      if (texture_) {
        texture_->Finish();
      }
      texture_ = std::make_shared<web::VideoFrameTexture>(size);
    }
    texture_->Publish(video_frame);
  }

private:
  val holder_;
  std::shared_ptr<web::VideoFrameTexture> texture_;
};

void PublishWebFrame(double identity, val video_frame, double width, double height) {
  const auto found = g_web_players.find(static_cast<std::uint64_t>(identity));
  if (found != g_web_players.end()) {
    if (auto player = found->second.lock()) {
      player->PublishFrame(video_frame, width, height);
    }
  }
}

EMSCRIPTEN_BINDINGS(huxerui_media_web_player) {
  emscripten::function("huxeruiMediaWebPublishFrame", &PublishWebFrame);
}

} // namespace

void InstallPlatform(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<PlayerBackend>, MediaPlayerOptions>(
      player_type, [](UiWindow& ui_window, const MediaPlayerOptions& options) -> std::shared_ptr<PlayerBackend> {
        auto bundle = val::module_property("createMediaPlayerBundle")();
        web::JavaScriptPlatformModuleFactory<std::shared_ptr<PlayerBackend>> factory{
            .factory = bundle["factory"],
            .create = [holder = bundle["holder"], options](PlatformChannel channel) -> std::shared_ptr<PlayerBackend> {
              auto player = std::make_shared<WebPlayer>(std::move(channel), holder, options);
              player->RegisterAndConnect();
              return player;
            },
        };
        return factory(ui_window);
      });
}

} // namespace huxerui::media::detail
