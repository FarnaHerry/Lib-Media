#include <huxerui/android/external_texture.h>
#include <huxerui/android/platform_registry.h>

#include "media_video_android.h"
#include "player/channel_player.h"
#include "player/state.h"

#include <mutex>
#include <unordered_map>

namespace huxerui::media::detail {

namespace {

class AndroidPlayer;

std::mutex g_android_players_mutex;
std::unordered_map<std::uint64_t, std::weak_ptr<AndroidPlayer>> g_android_players;

class AndroidPlayer final : public ChannelPlayer {
public:
  AndroidPlayer(PlatformChannel channel, MediaPlayerOptions options)
      : ChannelPlayer(std::move(channel), std::move(options)) {}

  ~AndroidPlayer() override {
    {
      std::lock_guard lock(g_android_players_mutex);
      g_android_players.erase(Identity());
    }
    std::lock_guard tex_lock(texture_mutex_);
    if (texture_) {
      texture_->Finish();
      texture_.reset();
    }
  }

  void RegisterAndConnect() {
    {
      std::lock_guard lock(g_android_players_mutex);
      g_android_players[Identity()] = std::static_pointer_cast<AndroidPlayer>(shared_from_this());
    }
    Connect();
  }

  jobject AttachSurface(JNIEnv* env, int width, int height) {
    const int safe_w = width > 0 ? width : 16;
    const int safe_h = height > 0 ? height : 16;
    auto created = android::SurfaceStreamTexture::Create(
        env, Size{static_cast<float>(safe_w), static_cast<float>(safe_h)}, safe_w, safe_h);
    auto surface = created->Surface(env);
    {
      std::lock_guard lock(texture_mutex_);
      if (texture_) {
        texture_->Finish();
      }
      texture_ = std::move(created);
    }
    return surface.Release();
  }

  void ResizeSurface(JNIEnv* env, int width, int height) {
    if (width <= 0 || height <= 0) {
      return;
    }
    std::shared_ptr<android::SurfaceStreamTexture> current;
    {
      std::lock_guard lock(texture_mutex_);
      current = texture_;
    }
    if (current) {
      current->SetDefaultBufferSize(env, width, height);
    }
  }

  std::shared_ptr<ExternalTexture> Texture() override {
    std::lock_guard lock(texture_mutex_);
    return texture_;
  }

private:
  mutable std::mutex texture_mutex_;
  std::shared_ptr<android::SurfaceStreamTexture> texture_;
};

std::shared_ptr<AndroidPlayer> FindAndroidPlayer(std::uint64_t identity) {
  std::lock_guard lock(g_android_players_mutex);
  const auto found = g_android_players.find(identity);
  return found == g_android_players.end() ? nullptr : found->second.lock();
}

} // namespace

void InstallPlatform(ApplicationContext& context) {
  InstallSurfacePreview(context);
  auto prepared = std::make_shared<std::shared_ptr<android::detail::PreparedJavaPlatformModuleFactory>>();
  context.RegisterPlatformModule<std::shared_ptr<PlayerBackend>, MediaPlayerOptions>(
      player_type,
      [prepared](Runtime& runtime, const MediaPlayerOptions& options) -> std::shared_ptr<PlayerBackend> {
        if (!*prepared) {
          *prepared =
              android::detail::PrepareJavaPlatformModuleFactory(runtime, "org.huxerui.lib.media.MediaPlayerModule$Factory");
        }
        PlatformChannel channel = android::detail::CreateJavaPlatformModule(*prepared, {});
        auto player = std::make_shared<AndroidPlayer>(std::move(channel), options);
        player->RegisterAndConnect();
        return player;
      });
}

} // namespace huxerui::media::detail

extern "C" JNIEXPORT jobject JNICALL
Java_org_huxerui_lib_media_MediaPlayerModule_nativeAttachSurface(JNIEnv* env, jclass, jlong identity, jint width,
                                                                 jint height) {
  try {
    if (auto player = huxerui::media::detail::FindAndroidPlayer(static_cast<std::uint64_t>(identity))) {
      return player->AttachSurface(env, width, height);
    }
  } catch (...) {
  }
  return nullptr;
}

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_media_MediaPlayerModule_nativeResizeSurface(JNIEnv* env, jclass, jlong identity, jint width,
                                                                 jint height) {
  try {
    if (auto player = huxerui::media::detail::FindAndroidPlayer(static_cast<std::uint64_t>(identity))) {
      player->ResizeSurface(env, width, height);
    }
  } catch (...) {
  }
}
