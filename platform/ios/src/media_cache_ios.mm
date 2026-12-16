#import <Foundation/Foundation.h>

#include "cache/backend.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

namespace {

std::optional<std::uint64_t> ParseTotalFromContentRange(NSString* header) {
  if (!header || header.length == 0) {
    return std::nullopt;
  }
  const std::string text(header.UTF8String);
  const auto slash = text.rfind('/');
  if (slash == std::string::npos || slash + 1 >= text.size()) {
    return std::nullopt;
  }
  const auto total_str = text.substr(slash + 1);
  if (total_str == "*") {
    return std::nullopt;
  }
  try {
    return std::stoull(total_str);
  } catch (...) {
    return std::nullopt;
  }
}

} // namespace

@interface HUXMediaFetchDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic, assign) const std::atomic<bool>* cancelled;
@property(nonatomic, assign) const std::function<bool(const huxerui::media::detail::HttpFetchResponse&)>* onHeaders;
@property(nonatomic, assign) const std::function<bool(const std::uint8_t*, std::size_t)>* onChunk;
@property(nonatomic, assign) std::mutex* mutex;
@property(nonatomic, assign) std::condition_variable* cv;
@property(nonatomic, assign) bool* done;
@property(nonatomic, assign) bool* succeeded;
@property(nonatomic, assign) bool* abortedByCallback;
@property(nonatomic, assign) std::string* errorMessage;
@end

@implementation HUXMediaFetchDelegate

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
  (void)session;
  if (self.cancelled && self.cancelled->load()) {
    completionHandler(NSURLSessionResponseCancel);
    return;
  }
  huxerui::media::detail::HttpFetchResponse parsed;
  if (response.URL.absoluteString.length > 0) {
    parsed.final_url = response.URL.absoluteString.UTF8String;
  }
  if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
    auto* http = static_cast<NSHTTPURLResponse*>(response);
    parsed.status_code = static_cast<int>(http.statusCode);
    if (http.MIMEType.length > 0) {
      parsed.content_type = http.MIMEType.UTF8String;
    }
    if (http.expectedContentLength >= 0) {
      parsed.content_length = static_cast<std::uint64_t>(http.expectedContentLength);
    }
    NSString* contentRange = [http valueForHTTPHeaderField:@"Content-Range"];
    parsed.total_length = ParseTotalFromContentRange(contentRange);
    NSString* acceptRanges = [http valueForHTTPHeaderField:@"Accept-Ranges"];
    parsed.accept_ranges = acceptRanges && [[acceptRanges lowercaseString] containsString:@"bytes"];
  }
  const bool keepGoing = self.onHeaders ? (*self.onHeaders)(parsed) : true;
  if (!keepGoing) {
    if (self.abortedByCallback) {
      *self.abortedByCallback = true;
    }
    [dataTask cancel];
    completionHandler(NSURLSessionResponseCancel);
    return;
  }
  completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)dataTask didReceiveData:(NSData*)data {
  (void)session;
  if (self.cancelled && self.cancelled->load()) {
    [dataTask cancel];
    return;
  }
  if (self.onChunk && data.length > 0) {
    const bool keepGoing = (*self.onChunk)(static_cast<const std::uint8_t*>(data.bytes), data.length);
    if (!keepGoing) {
      if (self.abortedByCallback) {
        *self.abortedByCallback = true;
      }
      [dataTask cancel];
    }
  }
}

- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
  (void)session;
  (void)task;
  if (!self.mutex || !self.done || !self.succeeded || !self.cv) {
    return;
  }
  std::lock_guard lock(*self.mutex);
  if (error) {
    if (self.abortedByCallback && *self.abortedByCallback) {
      *self.succeeded = true;
    } else {
      *self.succeeded = false;
      if (self.errorMessage && error.localizedDescription) {
        *self.errorMessage = error.localizedDescription.UTF8String;
      }
    }
  } else {
    *self.succeeded = true;
  }
  *self.done = true;
  self.cv->notify_all();
}

@end

namespace huxerui::media::detail {

namespace {

struct PooledSession {
  __strong NSURLSession* session = nil;
  __strong HUXMediaFetchDelegate* delegate = nil;
};

class SessionPool {
public:
  PooledSession Acquire() {
    {
      std::lock_guard lock(mutex_);
      if (!idle_.empty()) {
        PooledSession entry = std::move(idle_.back());
        idle_.pop_back();
        return entry;
      }
    }
    HUXMediaFetchDelegate* delegate = [HUXMediaFetchDelegate new];
    NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    cfg.URLCache = nil;
    NSOperationQueue* queue = [NSOperationQueue new];
    queue.maxConcurrentOperationCount = 1;
    NSURLSession* session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:queue];
    return {session, delegate};
  }

  void Release(PooledSession entry) {
    entry.delegate.cancelled = nullptr;
    entry.delegate.onHeaders = nullptr;
    entry.delegate.onChunk = nullptr;
    entry.delegate.mutex = nullptr;
    entry.delegate.cv = nullptr;
    entry.delegate.done = nullptr;
    entry.delegate.succeeded = nullptr;
    entry.delegate.abortedByCallback = nullptr;
    entry.delegate.errorMessage = nullptr;
    {
      std::lock_guard lock(mutex_);
      if (idle_.size() < 8) {
        idle_.push_back(std::move(entry));
        return;
      }
    }
    [entry.session invalidateAndCancel];
  }

private:
  std::mutex mutex_;
  std::vector<PooledSession> idle_;
};

SessionPool& SharedSessionPool() {
  static auto* pool = new SessionPool();
  return *pool;
}

} // namespace

bool PlatformHttpFetch(const HttpFetchRequest& request, const std::atomic<bool>& cancelled,
                       const std::function<bool(const HttpFetchResponse&)>& on_headers,
                       const std::function<bool(const std::uint8_t*, std::size_t)>& on_chunk,
                       std::string& error_message) {
  @autoreleasepool {
    NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:request.url.c_str()]];
    if (!url) {
      error_message = "Invalid media URL";
      return false;
    }
    NSMutableURLRequest* urlRequest = [NSMutableURLRequest requestWithURL:url
                                                              cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                          timeoutInterval:20.0];
    urlRequest.HTTPMethod = request.head_only ? @"HEAD" : @"GET";
    for (const auto& [name, value] : request.headers) {
      [urlRequest setValue:[NSString stringWithUTF8String:value.c_str()]
        forHTTPHeaderField:[NSString stringWithUTF8String:name.c_str()]];
    }
    if (request.range_start) {
      std::string range = "bytes=" + std::to_string(*request.range_start) + "-";
      if (request.range_end) {
        range += std::to_string(*request.range_end);
      }
      [urlRequest setValue:[NSString stringWithUTF8String:range.c_str()] forHTTPHeaderField:@"Range"];
    }

    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool succeeded = false;
    bool aborted_by_callback = false;

    PooledSession pooled = SharedSessionPool().Acquire();
    pooled.delegate.cancelled = &cancelled;
    pooled.delegate.onHeaders = &on_headers;
    pooled.delegate.onChunk = &on_chunk;
    pooled.delegate.mutex = &mutex;
    pooled.delegate.cv = &cv;
    pooled.delegate.done = &done;
    pooled.delegate.succeeded = &succeeded;
    pooled.delegate.abortedByCallback = &aborted_by_callback;
    pooled.delegate.errorMessage = &error_message;

    NSURLSessionDataTask* task = [pooled.session dataTaskWithRequest:urlRequest];
    [task resume];

    {
      std::unique_lock lock(mutex);
      while (!done) {
        if (cancelled.load()) {
          [task cancel];
        }
        cv.wait_for(lock, std::chrono::milliseconds(50));
      }
    }
    SharedSessionPool().Release(std::move(pooled));
    return succeeded && !cancelled.load();
  }
}

} // namespace huxerui::media::detail
