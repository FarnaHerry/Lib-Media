#include <huxerui/android/jni.h>
#include <huxerui/android/platform_registry.h>

#include "cache/backend.h"

#include <atomic>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace huxerui::media::detail {

namespace {

inline constexpr char android_cache_env_type[] = "huxerui/media/cache_env";

struct AndroidCacheBridge {
  JavaVM* vm = nullptr;
  jobject app_context = nullptr;
  jclass module_class = nullptr;
  jmethodID open_method = nullptr;
  jmethodID evict_method = nullptr;
  jmethodID clear_method = nullptr;
  jmethodID usage_method = nullptr;
  jmethodID start_prefetch_method = nullptr;
  jmethodID cancel_prefetch_method = nullptr;
};

struct PrefetchCallbackEntry {
  std::shared_ptr<PrefetchImpl> state;
  std::function<void(const MediaPrefetchProgress&)> on_progress;
  std::function<void(std::optional<MediaError>)> on_complete;
};

std::mutex g_bridge_mutex;
std::shared_ptr<AndroidCacheBridge> g_bridge;
std::mutex g_prefetch_mutex;
std::atomic<std::uint64_t> g_next_prefetch_id{1};
std::unordered_map<std::uint64_t, PrefetchCallbackEntry> g_prefetch_entries;

struct ScopedJniEnv {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  bool attached = false;

  explicit ScopedJniEnv(JavaVM* java_vm) : vm(java_vm) {
    if (!vm) {
      return;
    }
    const jint status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
      if (vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
        attached = true;
      }
    }
  }

  ~ScopedJniEnv() {
    if (attached && vm) {
      vm->DetachCurrentThread();
    }
  }
};

std::shared_ptr<AndroidCacheBridge> InitBridge(Runtime& runtime) {
  std::lock_guard lock(g_bridge_mutex);
  if (g_bridge) {
    return g_bridge;
  }
  const auto penv = android::GetPlatformEnv(runtime);
  JNIEnv* env = penv.jni;
  auto bridge = std::make_shared<AndroidCacheBridge>();
  if (env->GetJavaVM(&bridge->vm) != JNI_OK || !bridge->vm) {
    throw std::runtime_error("HuxerUI Android media cache could not acquire JavaVM");
  }
  bridge->app_context = env->NewGlobalRef(penv.context);
  jclass context_cls = env->GetObjectClass(penv.context);
  jmethodID get_loader = env->GetMethodID(context_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
  jobject loader = env->CallObjectMethod(penv.context, get_loader);
  jclass loader_cls = env->GetObjectClass(loader);
  jmethodID load_class = env->GetMethodID(loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
  jstring class_name = env->NewStringUTF("org.huxerui.lib.media.MediaCacheModule");
  jobject loaded = env->CallObjectMethod(loader, load_class, class_name);
  env->DeleteLocalRef(class_name);
  env->DeleteLocalRef(loader_cls);
  env->DeleteLocalRef(loader);
  env->DeleteLocalRef(context_cls);
  if (env->ExceptionCheck() || !loaded) {
    env->ExceptionClear();
    throw std::runtime_error("HuxerUI Android MediaCacheModule class could not be loaded");
  }
  bridge->module_class = static_cast<jclass>(env->NewGlobalRef(loaded));
  env->DeleteLocalRef(loaded);
  bridge->open_method = env->GetStaticMethodID(
      bridge->module_class, "open", "(Landroid/content/Context;Ljava/lang/String;J)Ljava/lang/String;");
  bridge->evict_method = env->GetStaticMethodID(
      bridge->module_class, "evict", "(Landroid/content/Context;Ljava/lang/String;JLjava/lang/String;)V");
  bridge->clear_method = env->GetStaticMethodID(
      bridge->module_class, "clear", "(Landroid/content/Context;Ljava/lang/String;J)V");
  bridge->usage_method = env->GetStaticMethodID(
      bridge->module_class, "usageBytes", "(Landroid/content/Context;Ljava/lang/String;J)J");
  bridge->start_prefetch_method = env->GetStaticMethodID(
      bridge->module_class, "startPrefetch",
      "(Landroid/content/Context;Ljava/lang/String;JJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;"
      "[Ljava/lang/String;[Ljava/lang/String;J)V");
  bridge->cancel_prefetch_method = env->GetStaticMethodID(bridge->module_class, "cancelPrefetch", "(J)V");
  if (env->ExceptionCheck() || !bridge->open_method || !bridge->evict_method || !bridge->clear_method ||
      !bridge->usage_method || !bridge->start_prefetch_method || !bridge->cancel_prefetch_method) {
    env->ExceptionClear();
    throw std::runtime_error("HuxerUI Android MediaCacheModule JNI signatures are incomplete");
  }
  g_bridge = bridge;
  return bridge;
}

class AndroidCacheImpl final : public CacheImpl {
public:
  AndroidCacheImpl(std::shared_ptr<AndroidCacheBridge> bridge, MediaCacheConfig config)
      : bridge_(std::move(bridge)), config_(std::move(config)) {
    ScopedJniEnv scope(bridge_->vm);
    if (!scope.env) {
      throw std::runtime_error("HuxerUI Android media cache JNI thread attachment failed");
    }
    jstring jdir = scope.env->NewStringUTF(config_.directory.c_str());
    auto resolved = static_cast<jstring>(scope.env->CallStaticObjectMethod(
        bridge_->module_class, bridge_->open_method, bridge_->app_context, jdir,
        static_cast<jlong>(config_.max_bytes)));
    scope.env->DeleteLocalRef(jdir);
    if (scope.env->ExceptionCheck() || !resolved) {
      scope.env->ExceptionClear();
      throw std::runtime_error("HuxerUI Android media cache could not open SimpleCache directory");
    }
    const char* chars = scope.env->GetStringUTFChars(resolved, nullptr);
    if (chars) {
      config_.directory = chars;
      scope.env->ReleaseStringUTFChars(resolved, chars);
    }
    scope.env->DeleteLocalRef(resolved);
  }

  MediaCacheConfig Config() const override {
    return config_;
  }

  MediaPrefetchTask Prefetch(const MediaSource& source, const MediaPrefetchOptions& options,
                             std::function<void(const MediaPrefetchProgress&)> on_progress,
                             std::function<void(std::optional<MediaError>)> on_complete) override {
    auto task = std::make_shared<PrefetchImpl>();
    const auto& input = InternalAccess::Source(source);
    const auto* http = std::get_if<MediaHttpSource>(&input);
    if (!http) {
      task->active.store(false);
      if (on_complete) {
        on_complete(MediaError{MediaErrorCode::Unsupported, "HuxerUI media cache only prefetches HTTP(S) sources", {},
                               false});
      }
      return InternalAccess::WrapPrefetch(std::move(task));
    }
    const std::uint64_t task_id = g_next_prefetch_id++;
    auto bridge = bridge_;
    task->on_cancel = [bridge, task_id] {
      {
        std::lock_guard lock(g_prefetch_mutex);
        g_prefetch_entries.erase(task_id);
      }
      ScopedJniEnv scope(bridge->vm);
      if (scope.env) {
        scope.env->CallStaticVoidMethod(bridge->module_class, bridge->cancel_prefetch_method,
                                        static_cast<jlong>(task_id));
        if (scope.env->ExceptionCheck()) {
          scope.env->ExceptionClear();
        }
      }
    };
    {
      std::lock_guard lock(g_prefetch_mutex);
      g_prefetch_entries.emplace(task_id, PrefetchCallbackEntry{task, std::move(on_progress), std::move(on_complete)});
    }
    ScopedJniEnv scope(bridge_->vm);
    if (!scope.env) {
      task->active.store(false);
      return InternalAccess::WrapPrefetch(std::move(task));
    }
    jstring jdir = scope.env->NewStringUTF(config_.directory.c_str());
    jstring jurl = scope.env->NewStringUTF(http->url.c_str());
    jstring jkey = scope.env->NewStringUTF(http->cache_key.c_str());
    jstring jmime = scope.env->NewStringUTF(http->mime_type.c_str());
    jclass string_cls = scope.env->FindClass("java/lang/String");
    const jsize count = static_cast<jsize>(http->headers.size());
    jobjectArray jnames = scope.env->NewObjectArray(count, string_cls, nullptr);
    jobjectArray jvals = scope.env->NewObjectArray(count, string_cls, nullptr);
    jsize idx = 0;
    for (const auto& [name, value] : http->headers) {
      jstring jn = scope.env->NewStringUTF(name.c_str());
      jstring jv = scope.env->NewStringUTF(value.c_str());
      scope.env->SetObjectArrayElement(jnames, idx, jn);
      scope.env->SetObjectArrayElement(jvals, idx, jv);
      scope.env->DeleteLocalRef(jn);
      scope.env->DeleteLocalRef(jv);
      ++idx;
    }
    scope.env->CallStaticVoidMethod(bridge_->module_class, bridge_->start_prefetch_method, bridge_->app_context, jdir,
                                    static_cast<jlong>(config_.max_bytes), static_cast<jlong>(task_id), jurl, jkey,
                                    jmime, jnames, jvals, static_cast<jlong>(options.max_bytes));
    if (scope.env->ExceptionCheck()) {
      scope.env->ExceptionClear();
    }
    scope.env->DeleteLocalRef(jvals);
    scope.env->DeleteLocalRef(jnames);
    scope.env->DeleteLocalRef(string_cls);
    scope.env->DeleteLocalRef(jmime);
    scope.env->DeleteLocalRef(jkey);
    scope.env->DeleteLocalRef(jurl);
    scope.env->DeleteLocalRef(jdir);
    return InternalAccess::WrapPrefetch(std::move(task));
  }

  void Evict(std::string_view cache_key) override {
    ScopedJniEnv scope(bridge_->vm);
    if (!scope.env) {
      return;
    }
    jstring jdir = scope.env->NewStringUTF(config_.directory.c_str());
    const std::string key_str(cache_key);
    jstring jkey = scope.env->NewStringUTF(key_str.c_str());
    scope.env->CallStaticVoidMethod(bridge_->module_class, bridge_->evict_method, bridge_->app_context, jdir,
                                    static_cast<jlong>(config_.max_bytes), jkey);
    if (scope.env->ExceptionCheck()) {
      scope.env->ExceptionClear();
    }
    scope.env->DeleteLocalRef(jkey);
    scope.env->DeleteLocalRef(jdir);
  }

  void Clear() override {
    ScopedJniEnv scope(bridge_->vm);
    if (!scope.env) {
      return;
    }
    jstring jdir = scope.env->NewStringUTF(config_.directory.c_str());
    scope.env->CallStaticVoidMethod(bridge_->module_class, bridge_->clear_method, bridge_->app_context, jdir,
                                    static_cast<jlong>(config_.max_bytes));
    if (scope.env->ExceptionCheck()) {
      scope.env->ExceptionClear();
    }
    scope.env->DeleteLocalRef(jdir);
  }

  std::uint64_t UsageBytes() const override {
    ScopedJniEnv scope(bridge_->vm);
    if (!scope.env) {
      return 0;
    }
    jstring jdir = scope.env->NewStringUTF(config_.directory.c_str());
    const jlong bytes = scope.env->CallStaticLongMethod(bridge_->module_class, bridge_->usage_method,
                                                        bridge_->app_context, jdir,
                                                        static_cast<jlong>(config_.max_bytes));
    if (scope.env->ExceptionCheck()) {
      scope.env->ExceptionClear();
      scope.env->DeleteLocalRef(jdir);
      return 0;
    }
    scope.env->DeleteLocalRef(jdir);
    return bytes > 0 ? static_cast<std::uint64_t>(bytes) : 0;
  }

private:
  std::shared_ptr<AndroidCacheBridge> bridge_;
  MediaCacheConfig config_;
};

} // namespace

void InstallMediaCache(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<AndroidCacheBridge>>(
      android_cache_env_type, [](Runtime& runtime) -> std::shared_ptr<AndroidCacheBridge> { return InitBridge(runtime); });
}

std::shared_ptr<CacheImpl> OpenPlatformMediaCache(MediaCacheConfig config) {
  std::shared_ptr<AndroidCacheBridge> bridge;
  {
    std::lock_guard lock(g_bridge_mutex);
    bridge = g_bridge;
  }
  if (!bridge) {
    bridge = OpenPlatformModule<std::shared_ptr<AndroidCacheBridge>>(android_cache_env_type);
  }
  return std::make_shared<AndroidCacheImpl>(std::move(bridge), std::move(config));
}

} // namespace huxerui::media::detail

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_media_MediaCacheModule_nativeOnPrefetchProgress(JNIEnv*, jclass, jlong task_id,
                                                                     jlong cached_bytes, jlong total_bytes) {
  std::function<void(const huxerui::media::MediaPrefetchProgress&)> callback;
  {
    std::lock_guard lock(huxerui::media::detail::g_prefetch_mutex);
    const auto found = huxerui::media::detail::g_prefetch_entries.find(static_cast<std::uint64_t>(task_id));
    if (found == huxerui::media::detail::g_prefetch_entries.end() || found->second.state->cancelled.load()) {
      return;
    }
    callback = found->second.on_progress;
  }
  if (callback) {
    huxerui::media::MediaPrefetchProgress progress;
    progress.cached_bytes = cached_bytes > 0 ? static_cast<std::uint64_t>(cached_bytes) : 0;
    if (total_bytes > 0) {
      progress.total_bytes = static_cast<std::uint64_t>(total_bytes);
    }
    callback(progress);
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_media_MediaCacheModule_nativeOnPrefetchComplete(JNIEnv* env, jclass, jlong task_id,
                                                                     jstring error_code, jstring message,
                                                                     jstring platform_code) {
  huxerui::media::detail::PrefetchCallbackEntry entry;
  {
    std::lock_guard lock(huxerui::media::detail::g_prefetch_mutex);
    const auto found = huxerui::media::detail::g_prefetch_entries.find(static_cast<std::uint64_t>(task_id));
    if (found == huxerui::media::detail::g_prefetch_entries.end()) {
      return;
    }
    entry = std::move(found->second);
    huxerui::media::detail::g_prefetch_entries.erase(found);
  }
  entry.state->active.store(false);
  if (entry.state->cancelled.load() || !entry.on_complete) {
    return;
  }
  if (!error_code) {
    entry.on_complete(std::nullopt);
    return;
  }
  auto read_str = [&](jstring value) -> std::string {
    if (!value) {
      return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    std::string out = chars ? chars : "";
    if (chars) {
      env->ReleaseStringUTFChars(value, chars);
    }
    return out;
  };
  const std::string code_str = read_str(error_code);
  const auto code = code_str == "unsupported" ? huxerui::media::MediaErrorCode::Unsupported
                                              : huxerui::media::MediaErrorCode::Network;
  entry.on_complete(huxerui::media::MediaError{code, read_str(message), read_str(platform_code), false});
}
