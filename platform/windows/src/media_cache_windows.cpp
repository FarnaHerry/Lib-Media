#include "cache/backend.h"

#include <windows.h>
#include <winhttp.h>

#include <array>
#include <string>

namespace huxerui::media::detail {

namespace {

std::wstring ToWide(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int count = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring out(count, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), count);
  return out;
}

std::string ToUtf8(std::wstring_view wide) {
  if (wide.empty()) {
    return {};
  }
  const int count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
  std::string out(count, '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), count, nullptr, nullptr);
  return out;
}

std::string QueryHeader(HINTERNET request, DWORD info_level, const wchar_t* custom = nullptr) {
  DWORD size = 0;
  WinHttpQueryHeaders(request, info_level, custom ? custom : WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER,
                      &size, WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size < sizeof(wchar_t)) {
    return {};
  }
  std::wstring wide(size / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryHeaders(request, info_level, custom ? custom : WINHTTP_HEADER_NAME_BY_INDEX, wide.data(), &size,
                           WINHTTP_NO_HEADER_INDEX)) {
    return {};
  }
  while (!wide.empty() && wide.back() == L'\0') {
    wide.pop_back();
  }
  return ToUtf8(wide);
}

std::optional<std::uint64_t> ParseTotalFromContentRange(std::string_view text) {
  const auto slash = text.rfind('/');
  if (slash == std::string_view::npos || slash + 1 >= text.size()) {
    return std::nullopt;
  }
  const auto total = text.substr(slash + 1);
  if (total == "*") {
    return std::nullopt;
  }
  try {
    return std::stoull(std::string(total));
  } catch (...) {
    return std::nullopt;
  }
}

struct WinHttpHandle {
  HINTERNET handle = nullptr;

  ~WinHttpHandle() {
    if (handle) {
      WinHttpCloseHandle(handle);
    }
  }
};

} // namespace

bool PlatformHttpFetch(const HttpFetchRequest& request, const std::atomic<bool>& cancelled,
                       const std::function<bool(const HttpFetchResponse&)>& on_headers,
                       const std::function<bool(const std::uint8_t*, std::size_t)>& on_chunk,
                       std::string& error_message) {
  const std::wstring wide_url = ToWide(request.url);
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  components.dwHostNameLength = static_cast<DWORD>(-1);
  components.dwUrlPathLength = static_cast<DWORD>(-1);
  components.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &components)) {
    error_message = "Invalid media URL";
    return false;
  }
  const std::wstring host(components.lpszHostName, components.dwHostNameLength);
  std::wstring target(components.lpszUrlPath, components.dwUrlPathLength);
  if (components.dwExtraInfoLength > 0) {
    target.append(components.lpszExtraInfo, components.dwExtraInfoLength);
  }
  if (target.empty()) {
    target = L"/";
  }

  WinHttpHandle session{
      WinHttpOpen(L"HuxerUI-Media/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
  if (!session.handle) {
    error_message = "WinHTTP session initialization failed";
    return false;
  }
  WinHttpSetTimeouts(session.handle, 15000, 15000, 20000, 20000);
  WinHttpHandle connect{WinHttpConnect(session.handle, host.c_str(), components.nPort, 0)};
  if (!connect.handle) {
    error_message = "WinHTTP connect failed";
    return false;
  }
  const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
  WinHttpHandle req{WinHttpOpenRequest(connect.handle, request.head_only ? L"HEAD" : L"GET", target.c_str(), nullptr,
                                       WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags)};
  if (!req.handle) {
    error_message = "WinHTTP open request failed";
    return false;
  }

  for (const auto& [name, value] : request.headers) {
    const std::wstring header = ToWide(name + ": " + value);
    WinHttpAddRequestHeaders(req.handle, header.c_str(), static_cast<DWORD>(header.size()),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  }
  if (request.range_start) {
    std::string range = "Range: bytes=" + std::to_string(*request.range_start) + "-";
    if (request.range_end) {
      range += std::to_string(*request.range_end);
    }
    const std::wstring wide_range = ToWide(range);
    WinHttpAddRequestHeaders(req.handle, wide_range.c_str(), static_cast<DWORD>(wide_range.size()),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  }

  if (cancelled.load()) {
    return false;
  }
  if (!WinHttpSendRequest(req.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !WinHttpReceiveResponse(req.handle, nullptr)) {
    error_message = "WinHTTP request failed";
    return false;
  }

  HttpFetchResponse parsed;
  parsed.final_url = request.url;
  DWORD url_size = 0;
  WinHttpQueryOption(req.handle, WINHTTP_OPTION_URL, nullptr, &url_size);
  if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && url_size >= sizeof(wchar_t)) {
    std::wstring resolved_url(url_size / sizeof(wchar_t), L'\0');
    if (WinHttpQueryOption(req.handle, WINHTTP_OPTION_URL, resolved_url.data(), &url_size)) {
      while (!resolved_url.empty() && resolved_url.back() == L'\0') {
        resolved_url.pop_back();
      }
      if (!resolved_url.empty()) {
        parsed.final_url = ToUtf8(resolved_url);
      }
    }
  }
  DWORD status_code = 0;
  DWORD status_size = sizeof(status_code);
  if (WinHttpQueryHeaders(req.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                          &status_code, &status_size, WINHTTP_NO_HEADER_INDEX)) {
    parsed.status_code = static_cast<int>(status_code);
  }
  parsed.content_type = QueryHeader(req.handle, WINHTTP_QUERY_CONTENT_TYPE);
  const std::string content_length = QueryHeader(req.handle, WINHTTP_QUERY_CONTENT_LENGTH);
  if (!content_length.empty()) {
    try {
      parsed.content_length = std::stoull(content_length);
    } catch (...) {
    }
  }
  parsed.total_length = ParseTotalFromContentRange(QueryHeader(req.handle, WINHTTP_QUERY_CONTENT_RANGE));
  const std::string accept_ranges = QueryHeader(req.handle, WINHTTP_QUERY_ACCEPT_RANGES);
  parsed.accept_ranges = accept_ranges.find("bytes") != std::string::npos;

  if (on_headers && !on_headers(parsed)) {
    return !cancelled.load();
  }
  if (request.head_only) {
    return !cancelled.load();
  }

  std::array<std::uint8_t, 32768> buffer{};
  while (!cancelled.load()) {
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(req.handle, &available)) {
      error_message = "WinHTTP read check failed";
      return false;
    }
    if (available == 0) {
      break;
    }
    DWORD read = 0;
    const DWORD to_read = available < buffer.size() ? available : static_cast<DWORD>(buffer.size());
    if (!WinHttpReadData(req.handle, buffer.data(), to_read, &read)) {
      error_message = "WinHTTP read failed";
      return false;
    }
    if (read == 0) {
      break;
    }
    if (on_chunk && !on_chunk(buffer.data(), read)) {
      return !cancelled.load();
    }
  }
  return !cancelled.load();
}

} // namespace huxerui::media::detail
