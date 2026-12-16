#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

#include <huxerui/ios/external_texture.h>
#include <huxerui/ios/platform_registry.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "cache/backend.h"
#include "player/state.h"

@interface HUXIOSMediaObservation : NSObject
@property(nonatomic, copy) void (^changed)(NSString*);
@end

@implementation HUXIOSMediaObservation

- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary*)change
                       context:(void*)context {
  (void)object;
  (void)change;
  (void)context;
  if (self.changed) {
    self.changed(keyPath);
  }
}

@end

@interface HUXIOSMediaOutputDelegate : NSObject <AVPlayerItemOutputPullDelegate>
@property(nonatomic, copy) void (^mediaDataChanged)(void);
@end

@implementation HUXIOSMediaOutputDelegate

- (void)outputMediaDataWillChange:(AVPlayerItemOutput*)sender {
  (void)sender;
  if (self.mediaDataChanged) {
    self.mediaDataChanged();
  }
}

@end

@interface HUXIOSDisplayLinkProxy : NSObject
@property(nonatomic, copy) void (^tick)(void);
- (void)onTick:(CADisplayLink*)link;
@end

@implementation HUXIOSDisplayLinkProxy

- (void)onTick:(CADisplayLink*)link {
  (void)link;
  if (self.tick) {
    self.tick();
  }
}

@end

namespace huxerui::media::detail {

namespace {

std::atomic<int> g_active_audible_ios_players{0};

CMTime SeekTolerance(MediaSeekMode mode) {
  switch (mode) {
  case MediaSeekMode::Fast:
    return kCMTimePositiveInfinity;
  case MediaSeekMode::Exact:
    return kCMTimeZero;
  case MediaSeekMode::Default:
    return CMTimeMakeWithSeconds(0.05, 1000);
  }
  return CMTimeMakeWithSeconds(0.05, 1000);
}

class IOSPlayer final : public PlayerBackend, public std::enable_shared_from_this<IOSPlayer> {
public:
  explicit IOSPlayer(MediaPlayerOptions options) : options_(std::move(options)), audio_policy_(options_.audio_policy) {
    player_ = [AVPlayer new];
    player_.automaticallyWaitsToMinimizeStalling = (options_.buffer_profile != MediaBufferProfile::FastStart);
    player_.volume = static_cast<float>(volume_);
    player_.muted = muted_;
    if (@available(iOS 16.0, *)) {
      player_.defaultRate = static_cast<float>(rate_);
    }
    player_observation_ = [HUXIOSMediaObservation new];
  }

  ~IOSPlayer() override {
    StopDisplayLink();
    DetachCurrentItem();
    ReleaseAudioSessionIfHeld();
    if (interrupted_) {
      [[NSNotificationCenter defaultCenter] removeObserver:interrupted_];
      interrupted_ = nil;
    }
    if (did_enter_background_) {
      [[NSNotificationCenter defaultCenter] removeObserver:did_enter_background_];
      did_enter_background_ = nil;
    }
    if (will_enter_foreground_) {
      [[NSNotificationCenter defaultCenter] removeObserver:will_enter_foreground_];
      will_enter_foreground_ = nil;
    }
    if (player_ && player_observation_ && player_observed_) {
      player_observation_.changed = nil;
      [player_ removeObserver:player_observation_ forKeyPath:@"timeControlStatus"];
      player_observed_ = false;
    }
    player_observation_ = nil;
    player_ = nil;
  }

  void Prepare(const MediaSource& source, const MediaPrepareOptions& options, std::uint64_t generation) override {
    EnsurePlayerObserved();
    DetachCurrentItem();
    ReleaseAudioSessionIfHeld();
    source_ = source;
    generation_ = generation;
    pending_start_position_ = options.start_position;
    initial_seek_pending_ = false;
    play_intent_ = false;
    ready_ = false;
    first_frame_ = false;
    seeking_ = false;
    paused_first_frame_ticks_ = 0;

    const auto& input = InternalAccess::Source(source);
    NSURL* url = nil;
    NSDictionary* asset_options = nil;
    if (const auto* http = std::get_if<MediaHttpSource>(&input)) {
      std::string target_url = http->url;
      bool routed_through_cache = false;
      if (options.use_cache && options_.cache && options_.cache->IsValid()) {
        if (auto cache_impl = InternalAccess::Cache(*options_.cache)) {
          target_url = cache_impl->ResolvePlaybackUrl(*http);
          routed_through_cache = true;
        }
      }
      url = [NSURL URLWithString:[NSString stringWithUTF8String:target_url.c_str()]];
      if (!routed_through_cache && !http->headers.empty()) {
        NSMutableDictionary* headers = [NSMutableDictionary dictionaryWithCapacity:http->headers.size()];
        for (const auto& [name, value] : http->headers) {
          headers[[NSString stringWithUTF8String:name.c_str()]] = [NSString stringWithUTF8String:value.c_str()];
        }
        asset_options = @{@"AVURLAssetHTTPHeaderFieldsKey" : headers};
      }
    } else {
      auto file = std::get_if<File>(&input) ? std::optional<File>(std::get<File>(input))
                                            : std::get<FileReference>(input).AsFile();
      if (!file) {
        Error(MediaErrorCode::Unsupported, 0, true);
        return;
      }
      url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:file->Path().c_str()]];
    }
    if (!url) {
      Error(MediaErrorCode::InvalidSource, 0, true);
      return;
    }

    AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:asset_options];
    item_ = [AVPlayerItem playerItemWithAsset:asset];
    if (options_.buffer_profile == MediaBufferProfile::FastStart) {
      item_.preferredForwardBufferDuration = 2.0;
    }

    NSDictionary* pixel_attrs = @{
      (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey : @YES,
      (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{}
    };
    video_output_ = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:pixel_attrs];
    video_output_.suppressesPlayerRendering = YES;
    output_delegate_ = [HUXIOSMediaOutputDelegate new];
    std::weak_ptr<IOSPlayer> weak = shared_from_this();
    output_delegate_.mediaDataChanged = ^{
      dispatch_async(dispatch_get_main_queue(), ^{
        if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
          current->PumpVideoFrame();
        }
      });
    };
    [video_output_ setDelegate:output_delegate_ queue:dispatch_get_main_queue()];
    [item_ addOutput:video_output_];

    item_observation_ = [HUXIOSMediaObservation new];
    item_observation_.changed = ^(NSString* key) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
          current->ItemChanged(key);
        }
      });
    };
    for (NSString* key in ItemKeys()) {
      [item_ addObserver:item_observation_ forKeyPath:key options:NSKeyValueObservingOptionNew context:nullptr];
    }
    ended_ = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
                    object:item_
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification*) {
                  if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
                    current->play_intent_ = false;
                    current->ReleaseAudioSessionIfHeld();
                    current->StopDisplayLink();
                    current->Send(PlayerEventKind::Ended);
                  }
                }];
    failed_ = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVPlayerItemFailedToPlayToEndTimeNotification
                    object:item_
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* notification) {
                  if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
                    NSError* error = notification.userInfo[AVPlayerItemFailedToPlayToEndTimeErrorKey];
                    current->play_intent_ = false;
                    current->ReleaseAudioSessionIfHeld();
                    current->StopDisplayLink();
                    current->Error(MediaErrorCode::Decode, error.code, true);
                  }
                }];

    [player_ pause];
    [player_ replaceCurrentItemWithPlayerItem:item_];
    [video_output_ requestNotificationOfMediaDataChangeWithAdvanceInterval:0.03];
    ItemChanged(@"status");
  }

  void Clear() noexcept override {
    StopDisplayLink();
    DetachCurrentItem();
    ReleaseAudioSessionIfHeld();
    source_.reset();
    play_intent_ = false;
    ready_ = false;
    first_frame_ = false;
    seeking_ = false;
    initial_seek_pending_ = false;
    paused_first_frame_ticks_ = 0;
    pending_start_position_ = MediaTime{};
    if (texture_) {
      texture_->Finish();
      texture_.reset();
    }
  }

  void Play() override {
    play_intent_ = true;
    if (!item_ || !ready_ || initial_seek_pending_) {
      return;
    }
    SyncAudioSession();
    if (@available(iOS 16.0, *)) {
      player_.defaultRate = static_cast<float>(rate_);
      if (options_.buffer_profile == MediaBufferProfile::FastStart) {
        [player_ playImmediatelyAtRate:static_cast<float>(rate_)];
      } else {
        [player_ play];
      }
    } else {
      player_.rate = static_cast<float>(rate_);
    }
    UpdateDisplayLink();
  }

  void Pause() override {
    play_intent_ = false;
    [player_ pause];
    ReleaseAudioSessionIfHeld();
    UpdateDisplayLink();
    if (ready_) {
      Send(PlayerEventKind::Paused);
    }
  }

  void Seek(MediaTime position, MediaSeekMode mode, std::uint64_t seek_id) override {
    if (!item_) {
      Error(MediaErrorCode::SeekFailed, 0, false, seek_id);
      return;
    }
    seeking_ = true;
    UpdateDisplayLink();
    std::weak_ptr<IOSPlayer> weak = shared_from_this();
    const auto generation = generation_;
    const CMTime target = CMTimeMakeWithSeconds(position.count(), 1000000);
    const CMTime tolerance = SeekTolerance(mode);
    [player_ seekToTime:target
          toleranceBefore:tolerance
           toleranceAfter:tolerance
        completionHandler:^(BOOL finished) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
              current->seeking_ = false;
              current->PumpVideoFrame();
              current->UpdateDisplayLink();
              if (finished) {
                current->Send(PlayerEventKind::Seeked, seek_id);
              } else {
                current->Error(MediaErrorCode::SeekFailed, 0, false, seek_id);
              }
            }
          });
        }];
  }

  void SetVolume(double volume, bool muted) override {
    volume_ = volume;
    muted_ = muted;
    if (player_) {
      player_.volume = static_cast<float>(volume);
      player_.muted = muted;
    }
    if (ready_) {
      SyncAudioSession();
    }
  }

  void SetPlaybackRate(double rate) override {
    rate_ = rate;
    if (!player_) {
      return;
    }
    if (@available(iOS 16.0, *)) {
      player_.defaultRate = static_cast<float>(rate_);
    }
    if (play_intent_ && ready_ && player_.timeControlStatus == AVPlayerTimeControlStatusPlaying) {
      player_.rate = static_cast<float>(rate_);
    }
  }

  void SetAudioPolicy(MediaAudioPolicy policy) override {
    audio_policy_ = policy;
    if (ready_) {
      SyncAudioSession();
    }
  }

  void Poll() override {
    if (ready_) {
      Send(PlayerEventKind::Update);
    }
  }

  std::shared_ptr<ExternalTexture> Texture() override {
    return texture_;
  }

private:
  static NSArray<NSString*>* ItemKeys() {
    return @[ @"status", @"duration", @"loadedTimeRanges", @"presentationSize", @"playbackBufferEmpty" ];
  }

  void SyncAudioSession() {
    const bool want_active = audio_policy_ != MediaAudioPolicy::NeverFocus && play_intent_ && !muted_ && volume_ > 0.0;
    if (!want_active) {
      ReleaseAudioSessionIfHeld();
      return;
    }
    AVAudioSession* session = [AVAudioSession sharedInstance];
    const AVAudioSessionCategoryOptions opts =
        audio_policy_ == MediaAudioPolicy::Mix ? AVAudioSessionCategoryOptionMixWithOthers : 0;
    NSError* error = nil;
    [session setCategory:AVAudioSessionCategoryPlayback withOptions:opts error:&error];
    [session setActive:YES error:&error];
    if (!audio_session_held_) {
      audio_session_held_ = true;
      g_active_audible_ios_players.fetch_add(1);
    }
  }

  void ReleaseAudioSessionIfHeld() noexcept {
    if (!audio_session_held_) {
      return;
    }
    audio_session_held_ = false;
    if (g_active_audible_ios_players.fetch_sub(1) == 1) {
      NSError* error = nil;
      [[AVAudioSession sharedInstance] setActive:NO
                                     withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                           error:&error];
    }
  }

  void EnsurePlayerObserved() {
    if (player_observed_ || !player_) {
      return;
    }
    std::weak_ptr<IOSPlayer> weak = shared_from_this();
    player_observation_.changed = ^(NSString* key) {
      dispatch_async(dispatch_get_main_queue(), ^{
        if (auto current = weak.lock(); current && current->item_ && current->ready_) {
          if ([key isEqualToString:@"timeControlStatus"]) {
            current->UpdateDisplayLink();
            current->Send(current->player_.timeControlStatus == AVPlayerTimeControlStatusPlaying
                              ? PlayerEventKind::Playing
                          : current->player_.timeControlStatus == AVPlayerTimeControlStatusPaused
                              ? PlayerEventKind::Paused
                              : PlayerEventKind::Update);
          }
        }
      });
    };
    [player_ addObserver:player_observation_
             forKeyPath:@"timeControlStatus"
                options:NSKeyValueObservingOptionNew
                context:nullptr];
    interrupted_ = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVAudioSessionInterruptionNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* notification) {
                  auto current = weak.lock();
                  if (!current || !current->item_) {
                    return;
                  }
                  const auto type = [notification.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];
                  if (type == AVAudioSessionInterruptionTypeBegan) {
                    current->Send(PlayerEventKind::Interrupted);
                  } else {
                    const auto opts =
                        [notification.userInfo[AVAudioSessionInterruptionOptionKey] unsignedIntegerValue];
                    if ((opts & AVAudioSessionInterruptionOptionShouldResume) && current->play_intent_) {
                      current->Play();
                    }
                  }
                }];
    did_enter_background_ = [[NSNotificationCenter defaultCenter]
        addObserverForName:UIApplicationDidEnterBackgroundNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification*) {
                  if (auto current = weak.lock()) {
                    current->in_background_ = true;
                    current->UpdateDisplayLink();
                  }
                }];
    will_enter_foreground_ = [[NSNotificationCenter defaultCenter]
        addObserverForName:UIApplicationWillEnterForegroundNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification*) {
                  if (auto current = weak.lock()) {
                    current->in_background_ = false;
                    current->UpdateDisplayLink();
                    current->PumpVideoFrame();
                  }
                }];
    player_observed_ = true;
  }

  void DetachCurrentItem() noexcept {
    if (item_observation_ && item_) {
      item_observation_.changed = nil;
      for (NSString* key in ItemKeys()) {
        [item_ removeObserver:item_observation_ forKeyPath:key];
      }
    }
    item_observation_ = nil;
    if (ended_) {
      [[NSNotificationCenter defaultCenter] removeObserver:ended_];
      ended_ = nil;
    }
    if (failed_) {
      [[NSNotificationCenter defaultCenter] removeObserver:failed_];
      failed_ = nil;
    }
    if (video_output_) {
      [video_output_ setDelegate:nil queue:nil];
      if (item_) {
        [item_ removeOutput:video_output_];
      }
      video_output_ = nil;
    }
    if (output_delegate_) {
      output_delegate_.mediaDataChanged = nil;
      output_delegate_ = nil;
    }
    if (item_) {
      [item_ cancelPendingSeeks];
    }
    [player_ pause];
    [player_ replaceCurrentItemWithPlayerItem:nil];
    item_ = nil;
  }

  bool HasVideoTrack() const {
    if (!item_) {
      return false;
    }
    if (item_.presentationSize.width > 0 && item_.presentationSize.height > 0) {
      return true;
    }
    for (AVPlayerItemTrack* track in item_.tracks) {
      if ([track.assetTrack.mediaType isEqualToString:AVMediaTypeVideo]) {
        return true;
      }
    }
    return false;
  }

  void UpdateDisplayLink() {
    const bool waiting_paused_first_frame =
        ready_ && HasVideoTrack() && !first_frame_ && paused_first_frame_ticks_ < 120;
    const bool need_pump =
        !in_background_ && item_ && video_output_ && (play_intent_ || seeking_ || waiting_paused_first_frame);
    if (!need_pump) {
      if (display_link_) {
        display_link_.paused = YES;
      }
      return;
    }
    if (!display_link_) {
      display_link_proxy_ = [HUXIOSDisplayLinkProxy new];
      std::weak_ptr<IOSPlayer> weak = shared_from_this();
      display_link_proxy_.tick = ^{
        if (auto current = weak.lock()) {
          current->PumpVideoFrame();
        }
      };
      display_link_ = [CADisplayLink displayLinkWithTarget:display_link_proxy_ selector:@selector(onTick:)];
      [display_link_ addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    }
    display_link_.paused = NO;
  }

  void StopDisplayLink() noexcept {
    if (display_link_) {
      [display_link_ invalidate];
      display_link_ = nil;
    }
    if (display_link_proxy_) {
      display_link_proxy_.tick = nil;
      display_link_proxy_ = nil;
    }
  }

  void ApplyOrientationCompositionIfNeeded() {
    if (!item_ || item_.videoComposition || CMTIME_IS_INDEFINITE(item_.duration)) {
      return;
    }
    @try {
      for (AVPlayerItemTrack* item_track in item_.tracks) {
        AVAssetTrack* track = item_track.assetTrack;
        if (!track || ![track.mediaType isEqualToString:AVMediaTypeVideo]) {
          continue;
        }
        if (!CGAffineTransformIsIdentity(track.preferredTransform)) {
          AVMutableVideoComposition* composition =
              [AVMutableVideoComposition videoCompositionWithPropertiesOfAsset:item_.asset];
          if (composition && composition.renderSize.width > 0 && composition.renderSize.height > 0) {
            item_.videoComposition = composition;
          }
        }
        break;
      }
    } @catch (NSException*) {
      // Fall back to direct decoded pixel buffer output if the asset cannot build an AVVideoComposition.
    }
  }

  void PumpVideoFrame() {
    if (in_background_ || !item_ || !video_output_) {
      return;
    }
    CMTime query_time = [video_output_ itemTimeForHostTime:CACurrentMediaTime()];
    CVPixelBufferRef buffer = nullptr;
    if (CMTIME_IS_VALID(query_time) && [video_output_ hasNewPixelBufferForItemTime:query_time]) {
      buffer = [video_output_ copyPixelBufferForItemTime:query_time itemTimeForDisplay:nullptr];
    }
    if (!buffer && !first_frame_) {
      const CMTime current_time = item_.currentTime;
      if (CMTIME_IS_VALID(current_time)) {
        // While paused/prewarming, AVFoundation often returns NO from hasNewPixelBufferForItemTime even when frame 0 is ready.
        buffer = [video_output_ copyPixelBufferForItemTime:current_time itemTimeForDisplay:nullptr];
      }
      if (!buffer && !play_intent_ && !seeking_) {
        if (++paused_first_frame_ticks_ >= 120) {
          UpdateDisplayLink();
        }
      }
    }
    if (!buffer) {
      return;
    }
    const auto pixel_width = static_cast<float>(CVPixelBufferGetWidth(buffer));
    const auto pixel_height = static_cast<float>(CVPixelBufferGetHeight(buffer));
    const auto pres = item_.presentationSize;
    const Size size = (pres.width > 0 && pres.height > 0)
                          ? Size{static_cast<float>(pres.width), static_cast<float>(pres.height)}
                          : Size{pixel_width, pixel_height};
    const bool recreated = !texture_ || texture_->IntrinsicSize() != size;
    if (recreated) {
      if (texture_) {
        texture_->Finish();
      }
      texture_ = std::make_shared<ios::PixelBufferTexture>(size);
    }
    texture_->Publish(buffer);
    CVPixelBufferRelease(buffer);

    if (!first_frame_) {
      first_frame_ = true;
      Send(PlayerEventKind::FirstFrame);
      UpdateDisplayLink();
    } else if (recreated) {
      Send(PlayerEventKind::Update);
    }
  }

  PlayerSnapshot Snapshot() const {
    PlayerSnapshot value;
    const double position = CMTimeGetSeconds(player_.currentTime);
    if (std::isfinite(position) && position >= 0) {
      value.progress.position = MediaTime(position);
    }
    value.progress.sampled_at = std::chrono::steady_clock::now();
    const double duration = CMTimeGetSeconds(item_.duration);
    if (std::isfinite(duration) && duration >= 0) {
      value.progress.duration = MediaTime(duration);
    }
    if (ready_) {
      value.progress.buffered_ranges.emplace();
      for (NSValue* range in item_.loadedTimeRanges) {
        const auto time_range = range.CMTimeRangeValue;
        const double start = CMTimeGetSeconds(time_range.start);
        const double end = CMTimeGetSeconds(CMTimeRangeGetEnd(time_range));
        if (std::isfinite(start) && std::isfinite(end) && start >= 0 && end >= start) {
          value.progress.buffered_ranges->push_back({MediaTime(start), MediaTime(end)});
        }
      }
      value.seekability = item_.seekableTimeRanges.count > 0 && value.progress.duration ? MediaSeekability::Seekable
                                                                                        : MediaSeekability::NotSeekable;
      bool audio = false;
      bool video = false;
      for (AVPlayerItemTrack* track in item_.tracks) {
        audio = audio || [track.assetTrack.mediaType isEqualToString:AVMediaTypeAudio];
        video = video || [track.assetTrack.mediaType isEqualToString:AVMediaTypeVideo];
      }
      value.has_audio = audio;
      value.has_video = video;
      const auto size = item_.presentationSize;
      if (size.width > 0 && size.height > 0) {
        value.video_size = Size{static_cast<float>(size.width), static_cast<float>(size.height)};
      }
    }
    value.buffering = player_.timeControlStatus == AVPlayerTimeControlStatusWaitingToPlayAtSpecifiedRate ||
                      item_.playbackBufferEmpty;
    return value;
  }

  void Send(PlayerEventKind kind, std::uint64_t seek_id = 0) {
    if (emit) {
      emit({.generation = generation_, .kind = kind, .snapshot = Snapshot(), .seek_id = seek_id});
    }
  }

  void Error(MediaErrorCode code, NSInteger platform_code, bool fatal, std::uint64_t seek_id = 0) {
    if (platform_code == NSFileReadNoSuchFileError) {
      code = MediaErrorCode::NotFound;
    }
    if (platform_code == NSFileReadNoPermissionError) {
      code = MediaErrorCode::PermissionDenied;
    }
    if (emit) {
      emit({.generation = generation_,
            .kind = PlayerEventKind::Error,
            .seek_id = seek_id,
            .error = {code, "HuxerUI iOS media operation failed", std::to_string(platform_code), fatal}});
    }
  }

  void ItemChanged(NSString* key) {
    if ([key isEqualToString:@"status"]) {
      if (item_.status == AVPlayerItemStatusFailed) {
        Error(MediaErrorCode::Decode, item_.error.code, true);
      } else if (item_.status == AVPlayerItemStatusReadyToPlay && !ready_) {
        ApplyOrientationCompositionIfNeeded();
        if (pending_start_position_.count() > 0.0 && !initial_seek_pending_) {
          initial_seek_pending_ = true;
          double target_sec = pending_start_position_.count();
          const double dur = CMTimeGetSeconds(item_.duration);
          if (std::isfinite(dur) && dur >= 0.0) {
            target_sec = std::min(target_sec, dur);
          }
          std::weak_ptr<IOSPlayer> weak = shared_from_this();
          const auto generation = generation_;
          [player_ seekToTime:CMTimeMakeWithSeconds(target_sec, 1000000)
                toleranceBefore:kCMTimeZero
                 toleranceAfter:kCMTimeZero
              completionHandler:^(BOOL) {
                dispatch_async(dispatch_get_main_queue(), ^{
                  if (auto current = weak.lock(); current && current->generation_ == generation && current->item_) {
                    current->initial_seek_pending_ = false;
                    current->pending_start_position_ = MediaTime{};
                    current->ready_ = true;
                    current->Send(PlayerEventKind::Ready);
                    current->PumpVideoFrame();
                    current->UpdateDisplayLink();
                  }
                });
              }];
          return;
        }
        ready_ = true;
        Send(PlayerEventKind::Ready);
        PumpVideoFrame();
        UpdateDisplayLink();
      }
    } else if (ready_) {
      Send(PlayerEventKind::Update);
    }
  }

  MediaPlayerOptions options_;
  __strong AVPlayer* player_ = nil;
  __strong AVPlayerItem* item_ = nil;
  __strong AVPlayerItemVideoOutput* video_output_ = nil;
  __strong HUXIOSMediaOutputDelegate* output_delegate_ = nil;
  __strong HUXIOSMediaObservation* player_observation_ = nil;
  __strong HUXIOSMediaObservation* item_observation_ = nil;
  __strong id ended_ = nil;
  __strong id failed_ = nil;
  __strong id interrupted_ = nil;
  __strong id did_enter_background_ = nil;
  __strong id will_enter_foreground_ = nil;
  __strong CADisplayLink* display_link_ = nil;
  __strong HUXIOSDisplayLinkProxy* display_link_proxy_ = nil;
  std::shared_ptr<ios::PixelBufferTexture> texture_;
  std::optional<MediaSource> source_;
  std::uint64_t generation_ = 0;
  MediaTime pending_start_position_{};
  double volume_ = 1.0;
  double rate_ = 1.0;
  MediaAudioPolicy audio_policy_ = MediaAudioPolicy::ExclusiveWhenAudible;
  bool muted_ = false;
  bool ready_ = false;
  bool first_frame_ = false;
  bool play_intent_ = false;
  bool seeking_ = false;
  bool initial_seek_pending_ = false;
  bool player_observed_ = false;
  bool in_background_ = false;
  bool audio_session_held_ = false;
  int paused_first_frame_ticks_ = 0;
};

} // namespace

void InstallPlatform(ApplicationContext& context) {
  context.RegisterPlatformModule<std::shared_ptr<PlayerBackend>, MediaPlayerOptions>(
      player_type, [](Runtime&, const MediaPlayerOptions& options) -> std::shared_ptr<PlayerBackend> {
        return std::make_shared<IOSPlayer>(options);
      });
}

} // namespace huxerui::media::detail
