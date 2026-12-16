#pragma once

#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)

#include "backend.h"
#include "cache_store.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace huxerui::media::detail {

/// Loopback HTTP/1.1 Range and HLS caching proxy serving MediaCache entries to local platform players.
class LocalMediaProxy final {
public:
  explicit LocalMediaProxy(std::shared_ptr<CacheStore> store);

  ~LocalMediaProxy();

  LocalMediaProxy(const LocalMediaProxy&) = delete;
  LocalMediaProxy& operator=(const LocalMediaProxy&) = delete;

  std::string RegisterSource(const MediaHttpSource& source);

  std::uint16_t Port() const noexcept { return port_; }

private:
  struct Route {
    std::string url;
    std::map<std::string, std::string, std::less<>> headers;
    std::string cache_key;
    std::string group_key;
    std::string mime_type;
    bool is_hls = false;
  };

  std::string RegisterRouteLocked(Route route);

  void AcceptLoop();

  void WorkerLoop();

  void HandleClient(std::intptr_t client_socket);

  void ServeHlsPlaylist(std::intptr_t socket, const Route& route, bool head_only);

  void ServeProgressive(std::intptr_t socket, const Route& route, bool head_only,
                        std::optional<std::uint64_t> range_start, std::optional<std::uint64_t> range_end);

  std::shared_ptr<CacheStore> store_;
  std::intptr_t listen_socket_ = -1;
  std::uint16_t port_ = 0;
  std::atomic<bool> stopping_{false};
  std::thread accept_thread_;
  std::vector<std::thread> workers_;
  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<std::intptr_t> pending_clients_;
  std::mutex mutex_;
  std::uint64_t next_token_ = 1;
  std::unordered_map<std::string, Route> routes_;
  std::unordered_map<std::string, std::string> dedupe_tokens_;
};

} // namespace huxerui::media::detail

#endif
