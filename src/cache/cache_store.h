#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace huxerui::media::detail {

struct CacheEntryMeta {
  std::string key;
  std::string group_key;
  std::string content_type;
  std::string final_url;
  std::optional<std::uint64_t> total_length;
  std::uint64_t cached_bytes = 0;
  std::uint64_t last_access_ms = 0;
};

/// Thread-safe LRU disk cache storing leading byte prefixes and complete media segments.
class CacheStore final {
public:
  CacheStore(std::filesystem::path directory, std::uint64_t max_bytes);

  const std::filesystem::path& Directory() const noexcept { return directory_; }

  std::uint64_t MaxBytes() const noexcept { return max_bytes_; }

  std::optional<CacheEntryMeta> Lookup(std::string_view key);

  std::size_t ReadRange(std::string_view key, std::uint64_t offset, std::uint8_t* destination, std::size_t length);

  bool ReadComplete(std::string_view key, std::string& out_data, std::string* out_content_type = nullptr,
                    std::string* out_final_url = nullptr);

  bool WritePrefix(std::string_view key, std::string_view group_key, std::uint64_t offset, const std::uint8_t* data,
                   std::size_t length, std::optional<std::uint64_t> total_length, std::string_view content_type);

  bool PutComplete(std::string_view key, std::string_view group_key, const std::uint8_t* data, std::size_t length,
                   std::string_view content_type, std::string_view final_url = {});

  void EvictGroup(std::string_view group_key);

  void Clear();

  std::uint64_t UsageBytes() const;

private:
  struct Record {
    std::string hash;
    CacheEntryMeta meta;
  };

  static std::string HashKey(std::string_view key);

  static std::uint64_t NowMillis();

  std::filesystem::path DataPath(const std::string& hash) const;

  std::filesystem::path MetaPath(const std::string& hash) const;

  void LoadIndexLocked();

  void SaveMetaLocked(const Record& record) const;

  void RemoveRecordLocked(const std::string& key);

  void EvictIfNeededLocked(std::string_view protected_key);

  std::filesystem::path directory_;
  std::uint64_t max_bytes_ = 0;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, Record> records_;
  std::uint64_t total_bytes_ = 0;
};

} // namespace huxerui::media::detail
