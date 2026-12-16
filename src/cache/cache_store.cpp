#include "cache_store.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace huxerui::media::detail {

namespace {

std::string EscapeField(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '\r' || c == '\n' || c == '\0') {
      continue;
    }
    out.push_back(c);
  }
  return out;
}

} // namespace

CacheStore::CacheStore(std::filesystem::path directory, std::uint64_t max_bytes)
    : directory_(std::move(directory)), max_bytes_(max_bytes) {
  if (max_bytes_ == 0) {
    throw std::invalid_argument("HuxerUI media cache max_bytes must be positive");
  }
  std::error_code ec;
  std::filesystem::create_directories(directory_, ec);
  if (ec) {
    throw std::runtime_error("HuxerUI media cache could not create directory: " + directory_.string());
  }
  std::lock_guard lock(mutex_);
  LoadIndexLocked();
  EvictIfNeededLocked({});
}

std::string CacheStore::HashKey(std::string_view key) {
  // Two independent 64-bit FNV-1a lanes plus length yield a compact, collision-resistant 160-bit filename key.
  std::uint64_t h1 = 14695981039346656037ull;
  std::uint64_t h2 = 1099511628211ull ^ 0x9e3779b97f4a7c15ull;
  for (unsigned char c : key) {
    h1 ^= c;
    h1 *= 1099511628211ull;
    h2 ^= static_cast<std::uint64_t>(c) + 0x9e3779b97f4a7c15ull + (h2 << 6) + (h2 >> 2);
  }
  std::ostringstream out;
  out << std::hex << std::setfill('0') << std::setw(16) << h1 << std::setw(16) << h2 << std::setw(8)
      << static_cast<std::uint32_t>(key.size());
  return out.str();
}

std::uint64_t CacheStore::NowMillis() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

std::filesystem::path CacheStore::DataPath(const std::string& hash) const {
  return directory_ / (hash + ".dat");
}

std::filesystem::path CacheStore::MetaPath(const std::string& hash) const {
  return directory_ / (hash + ".meta");
}

void CacheStore::LoadIndexLocked() {
  records_.clear();
  total_bytes_ = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(directory_, ec)) {
    if (ec || !entry.is_regular_file()) {
      continue;
    }
    if (entry.path().extension() != ".meta") {
      continue;
    }
    std::ifstream input(entry.path());
    if (!input) {
      continue;
    }
    std::string magic, key, group_key, content_type, final_url, total_line, cached_line, access_line;
    if (!std::getline(input, magic) || (magic != "HUXMC1" && magic != "HUXMC2") || !std::getline(input, key) ||
        !std::getline(input, group_key) || !std::getline(input, content_type)) {
      continue;
    }
    if (magic == "HUXMC2" && !std::getline(input, final_url)) {
      continue;
    }
    if (!std::getline(input, total_line) || !std::getline(input, cached_line) || !std::getline(input, access_line)) {
      continue;
    }
    const std::string hash = entry.path().stem().string();
    const auto data_path = DataPath(hash);
    const auto actual_size = std::filesystem::file_size(data_path, ec);
    if (ec) {
      std::filesystem::remove(entry.path(), ec);
      continue;
    }
    Record record;
    record.hash = hash;
    record.meta.key = std::move(key);
    record.meta.group_key = std::move(group_key);
    record.meta.content_type = std::move(content_type);
    record.meta.final_url = std::move(final_url);
    try {
      const long long total_value = std::stoll(total_line);
      if (total_value >= 0) {
        record.meta.total_length = static_cast<std::uint64_t>(total_value);
      }
      record.meta.cached_bytes = std::min<std::uint64_t>(std::stoull(cached_line), actual_size);
      record.meta.last_access_ms = std::stoull(access_line);
    } catch (...) {
      continue;
    }
    total_bytes_ += record.meta.cached_bytes;
    records_.emplace(record.meta.key, std::move(record));
  }
}

void CacheStore::SaveMetaLocked(const Record& record) const {
  const auto meta_path = MetaPath(record.hash);
  const auto temp_path = directory_ / (record.hash + ".meta.tmp");
  {
    std::ofstream output(temp_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      return;
    }
    output << "HUXMC2\n"
           << EscapeField(record.meta.key) << '\n'
           << EscapeField(record.meta.group_key) << '\n'
           << EscapeField(record.meta.content_type) << '\n'
           << EscapeField(record.meta.final_url) << '\n'
           << (record.meta.total_length ? static_cast<long long>(*record.meta.total_length) : -1LL) << '\n'
           << record.meta.cached_bytes << '\n'
           << record.meta.last_access_ms << '\n';
  }
  std::error_code ec;
  std::filesystem::rename(temp_path, meta_path, ec);
  if (ec) {
    std::filesystem::remove(meta_path, ec);
    ec.clear();
    std::filesystem::rename(temp_path, meta_path, ec);
  }
}

void CacheStore::RemoveRecordLocked(const std::string& key) {
  const auto found = records_.find(key);
  if (found == records_.end()) {
    return;
  }
  total_bytes_ = total_bytes_ >= found->second.meta.cached_bytes ? total_bytes_ - found->second.meta.cached_bytes : 0;
  std::error_code ec;
  std::filesystem::remove(DataPath(found->second.hash), ec);
  std::filesystem::remove(MetaPath(found->second.hash), ec);
  records_.erase(found);
}

void CacheStore::EvictIfNeededLocked(std::string_view protected_key) {
  if (total_bytes_ <= max_bytes_) {
    return;
  }
  std::vector<std::pair<std::uint64_t, std::string>> order;
  order.reserve(records_.size());
  for (const auto& [key, record] : records_) {
    if (key == protected_key) {
      continue;
    }
    order.emplace_back(record.meta.last_access_ms, key);
  }
  std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& [_, key] : order) {
    if (total_bytes_ <= max_bytes_) {
      break;
    }
    RemoveRecordLocked(key);
  }
}

std::optional<CacheEntryMeta> CacheStore::Lookup(std::string_view key) {
  std::lock_guard lock(mutex_);
  const auto found = records_.find(std::string(key));
  if (found == records_.end()) {
    return {};
  }
  found->second.meta.last_access_ms = NowMillis();
  return found->second.meta;
}

std::size_t CacheStore::ReadRange(std::string_view key, std::uint64_t offset, std::uint8_t* destination,
                                  std::size_t length) {
  if (!destination || length == 0) {
    return 0;
  }
  std::filesystem::path path;
  std::uint64_t readable = 0;
  {
    std::lock_guard lock(mutex_);
    const auto found = records_.find(std::string(key));
    if (found == records_.end() || offset >= found->second.meta.cached_bytes) {
      return 0;
    }
    found->second.meta.last_access_ms = NowMillis();
    readable = std::min<std::uint64_t>(length, found->second.meta.cached_bytes - offset);
    path = DataPath(found->second.hash);
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return 0;
  }
  input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  input.read(reinterpret_cast<char*>(destination), static_cast<std::streamsize>(readable));
  const auto count = input.gcount();
  return count > 0 ? static_cast<std::size_t>(count) : 0;
}

bool CacheStore::ReadComplete(std::string_view key, std::string& out_data, std::string* out_content_type,
                              std::string* out_final_url) {
  std::filesystem::path path;
  std::uint64_t bytes = 0;
  {
    std::lock_guard lock(mutex_);
    const auto found = records_.find(std::string(key));
    if (found == records_.end()) {
      return false;
    }
    const auto& meta = found->second.meta;
    if (!meta.total_length || meta.cached_bytes < *meta.total_length) {
      return false;
    }
    found->second.meta.last_access_ms = NowMillis();
    bytes = *meta.total_length;
    path = DataPath(found->second.hash);
    if (out_content_type) {
      *out_content_type = meta.content_type;
    }
    if (out_final_url) {
      *out_final_url = meta.final_url;
    }
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  out_data.resize(static_cast<std::size_t>(bytes));
  if (bytes > 0) {
    input.read(out_data.data(), static_cast<std::streamsize>(bytes));
    if (static_cast<std::uint64_t>(input.gcount()) != bytes) {
      out_data.clear();
      return false;
    }
  }
  return true;
}

bool CacheStore::WritePrefix(std::string_view key, std::string_view group_key, std::uint64_t offset,
                             const std::uint8_t* data, std::size_t length, std::optional<std::uint64_t> total_length,
                             std::string_view content_type) {
  if (!data && length > 0) {
    return false;
  }
  std::lock_guard lock(mutex_);
  const std::string key_str(key);
  auto& record = records_[key_str];
  if (record.hash.empty()) {
    record.hash = HashKey(key_str);
    record.meta.key = key_str;
    record.meta.group_key = std::string(group_key);
  }
  if (!content_type.empty()) {
    record.meta.content_type = std::string(content_type);
  }
  if (total_length) {
    if (record.meta.total_length && *record.meta.total_length != *total_length) {
      total_bytes_ = total_bytes_ >= record.meta.cached_bytes ? total_bytes_ - record.meta.cached_bytes : 0;
      record.meta.cached_bytes = 0;
      std::error_code ec;
      std::filesystem::remove(DataPath(record.hash), ec);
    }
    record.meta.total_length = total_length;
  }
  if (offset > record.meta.cached_bytes) {
    return false;
  }
  const std::uint64_t end = offset + length;
  if (end > max_bytes_) {
    return false;
  }
  if (end > record.meta.cached_bytes) {
    const auto path = DataPath(record.hash);
    std::fstream file;
    if (record.meta.cached_bytes == 0 || !std::filesystem::exists(path)) {
      file.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
    } else {
      file.open(path, std::ios::binary | std::ios::in | std::ios::out);
    }
    if (!file) {
      return false;
    }
    const std::uint64_t skip = record.meta.cached_bytes - offset;
    const std::size_t write_len = static_cast<std::size_t>(end - record.meta.cached_bytes);
    file.seekp(static_cast<std::streamoff>(record.meta.cached_bytes), std::ios::beg);
    file.write(reinterpret_cast<const char*>(data + skip), static_cast<std::streamsize>(write_len));
    if (!file) {
      return false;
    }
    total_bytes_ += write_len;
    record.meta.cached_bytes = end;
  }
  record.meta.last_access_ms = NowMillis();
  SaveMetaLocked(record);
  EvictIfNeededLocked(key_str);
  return true;
}

bool CacheStore::PutComplete(std::string_view key, std::string_view group_key, const std::uint8_t* data,
                             std::size_t length, std::string_view content_type, std::string_view final_url) {
  if (length > max_bytes_) {
    return false;
  }
  std::lock_guard lock(mutex_);
  const std::string key_str(key);
  RemoveRecordLocked(key_str);
  Record record;
  record.hash = HashKey(key_str);
  record.meta.key = key_str;
  record.meta.group_key = std::string(group_key);
  record.meta.content_type = std::string(content_type);
  record.meta.final_url = std::string(final_url);
  record.meta.total_length = length;
  record.meta.cached_bytes = length;
  record.meta.last_access_ms = NowMillis();
  {
    std::ofstream output(DataPath(record.hash), std::ios::binary | std::ios::trunc);
    if (!output) {
      return false;
    }
    if (length > 0 && data) {
      output.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(length));
    }
    if (!output) {
      return false;
    }
  }
  total_bytes_ += length;
  SaveMetaLocked(record);
  records_.emplace(key_str, std::move(record));
  EvictIfNeededLocked(key_str);
  return true;
}

void CacheStore::EvictGroup(std::string_view group_key) {
  std::lock_guard lock(mutex_);
  std::vector<std::string> doomed;
  for (const auto& [key, record] : records_) {
    if (record.meta.group_key == group_key || key == group_key) {
      doomed.push_back(key);
    }
  }
  for (const auto& key : doomed) {
    RemoveRecordLocked(key);
  }
}

void CacheStore::Clear() {
  std::lock_guard lock(mutex_);
  std::vector<std::string> all_keys;
  all_keys.reserve(records_.size());
  for (const auto& [key, _] : records_) {
    all_keys.push_back(key);
  }
  for (const auto& key : all_keys) {
    RemoveRecordLocked(key);
  }
  total_bytes_ = 0;
}

std::uint64_t CacheStore::UsageBytes() const {
  std::lock_guard lock(mutex_);
  return total_bytes_;
}

} // namespace huxerui::media::detail
