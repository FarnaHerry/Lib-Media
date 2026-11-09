package org.huxerui.lib.media;

import android.content.Context;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;

import androidx.media3.common.AudioAttributes;
import androidx.media3.common.C;
import androidx.media3.common.MediaItem;
import androidx.media3.common.PlaybackException;
import androidx.media3.common.Player;
import androidx.media3.common.VideoSize;
import androidx.media3.datasource.DefaultHttpDataSource;
import androidx.media3.datasource.DataSource;
import androidx.media3.datasource.cache.CacheDataSource;
import androidx.media3.exoplayer.ExoPlayer;
import androidx.media3.exoplayer.source.DefaultMediaSourceFactory;

import org.huxerui.HuxerUIFileReference;
import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.PlatformPayload;

import java.lang.ref.WeakReference;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;

public final class MediaPlayerModule implements HuxerUIPlatformModule {
    private static final Map<Long, WeakReference<MediaPlayerModule>> sessions = new HashMap<>();

    /**
     * 网络媒体的 HTTP 参数。
     *
     * 默认的 `ExoPlayer.Builder(context)` 用的是一把「裸」的 DefaultHttpDataSource：
     *   * User-Agent 是 ExoPlayer 自己的默认串（有的 CDN 会按 UA 拦）；
     *   * **跨协议重定向是关的**（`allowCrossProtocolRedirects=false`）—— CDN 把 https 302 到
     *     另一个主机/协议时就整条放不出来，报的正是「could not play the source」；
     *   * 连接/读取超时都是 8 秒，弱网下很容易被判失败。
     * 这里把三条都配好（超时放宽到 15s/20s），直连才真的可用。
     */
    private static final String USER_AGENT = "acgu-media/1.0 (Android)";
    private static final int CONNECT_TIMEOUT_MS = 15_000;
    private static final int READ_TIMEOUT_MS = 20_000;
    private static final AudioAttributes AUDIO_ATTRIBUTES =
            new AudioAttributes.Builder()
                    .setUsage(C.USAGE_MEDIA)
                    .setContentType(C.AUDIO_CONTENT_TYPE_MOVIE)
                    .build();
    private final Context context;
    private final HuxerUIPlatformChannel.Events events;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private long identity;
    private long generation;
    private long seekId;
    private boolean ready;
    private boolean disposed;
    private double volume = 1;
    private boolean muted;
    /** 会话级偏好：最多预取多少秒（0 = 用 ExoPlayer 默认）。见 {@link BudgetLoadControl}。 */
    private double bufferBudgetSeconds;
    private BudgetLoadControl loadControl;
    private HttpCacheModule.Entry httpCache;
    private HuxerUIFileReference reference;
    ExoPlayer player;
    VideoSurfaceView surface;

    public static final class Factory implements HuxerUIPlatformModule.Factory {
        public Factory() {}
        @Override
        public HuxerUIPlatformModule create(
                Context context, PlatformPayload options, HuxerUIPlatformChannel.Events events) {
            options.requireNull();
            return new MediaPlayerModule(context, events);
        }
    }

    private MediaPlayerModule(Context context, HuxerUIPlatformChannel.Events events) {
        this.context = context;
        this.events = events;
    }

    static MediaPlayerModule find(long identity) {
        WeakReference<MediaPlayerModule> reference = sessions.get(identity);
        return reference == null ? null : reference.get();
    }

    @Override
    public HuxerUIPlatformChannel.Cancellation invoke(
            String method, PlatformPayload args, HuxerUIPlatformChannel.Result result) {
        if (disposed) {
            result.fail("media/disposed", "HuxerUI media session is disposed", PlatformPayload.nullValue());
            return null;
        }
        long commandGeneration = args.requireField("generation").requireInt64();
        if (!method.equals("initialize") && !method.equals("load") && !method.equals("volume")
                && !method.equals("bufferBudget")
                && commandGeneration != generation) {
            result.complete(PlatformPayload.nullValue());
            return null;
        }
        try {
            switch (method) {
                case "initialize":
                    identity = args.requireField("identity").requireInt64();
                    sessions.put(identity, new WeakReference<>(this));
                    break;
                case "load":
                    load(args, commandGeneration);
                    break;
                case "clear":
                    clear();
                    break;
                case "play":
                    if (player != null)
                        player.play();
                    break;
                case "pause":
                    if (player != null) {
                        player.pause();
                        send("paused");
                    }
                    break;
                case "seek":
                    if (player != null) {
                        seekId = args.requireField("seekId").requireInt64();
                        double milliseconds = args.requireField("position").requireDouble() * 1000;
                        if (milliseconds > Long.MAX_VALUE) {
                            error("seekFailed", "Seek exceeds the platform range", "", false);
                            break;
                        }
                        player.seekTo((long) milliseconds);
                        final ExoPlayer current = player;
                        handler.post(() -> {
                            if (player == current && !disposed)
                                completeSeek();
                        });
                    }
                    break;
                case "volume":
                    volume = args.requireField("volume").requireDouble();
                    final boolean wasMuted = muted;
                    muted = args.requireField("muted").requireBoolean();
                    if (player != null) {
                        // 预览虽然音量为 0，ExoPlayer 仍会在 play() 时申请音频焦点；催首帧会
                        // 使正在看的主视频收到 AUDIO_FOCUS_LOSS 并停住。静音角色不管理焦点，
                        // 晋升为有声主会话时再开启；只在角色变化时重配，避免每次音量更新重建音轨。
                        if (wasMuted != muted) {
                            player.setAudioAttributes(AUDIO_ATTRIBUTES, !muted);
                            player.setHandleAudioBecomingNoisy(!muted);
                        }
                        player.setVolume(muted ? 0 : (float) volume);
                    }
                    break;
                case "bufferBudget":
                    // 会话级偏好：改的是预算，不影响已经缓冲到的内容。
                    bufferBudgetSeconds = args.requireField("seconds").requireDouble();
                    if (loadControl != null)
                        loadControl.setBudgetUs(secondsToMicros(bufferBudgetSeconds));
                    break;
                case "poll":
                    if (ready)
                        send("update");
                    break;
                default:
                    throw new IllegalArgumentException("Unknown media command");
            }
            result.complete(PlatformPayload.nullValue());
        } catch (SecurityException exception) {
            error("permissionDenied", "Access to the media source was denied", "", true);
            result.complete(PlatformPayload.nullValue());
        } catch (RuntimeException exception) {
            error("output", "The platform media command failed", exception.getClass().getSimpleName(), true);
            result.complete(PlatformPayload.nullValue());
        } catch (Throwable failure) {
            // **连 Error 也接住**：媒体引擎那侧出 `NoClassDefFoundError` / `LinkageError` 这类
            // `Error` 时，原来的代码只接 RuntimeException，异常会穿过 JNI 边界把整个进程带走 ——
            // 用户看到的就是「点开视频直接闪退、日志什么都没有」。现在把它变成一条带类名与消息的
            // 错误事件（界面显示「播放失败」并写日志），至少能定位、且不会闪退。
            error("engine", "The media engine failed: " + failure,
                    failure.getClass().getName(), true);
            result.complete(PlatformPayload.nullValue());
        }
        return null;
    }

    private void load(PlatformPayload args, long nextGeneration) {
        clear();
        generation = nextGeneration;
        if (!args.requireField("headers").fields().isEmpty()) {
            error("unsupported", "Custom HTTP headers are not supported by this media adapter", "", true);
            return;
        }
        Uri uri;
        if (args.requireField("kind").requireString().equals("reference")) {
            reference = args.requireField("value").requireFileReference();
            uri = reference.uri();
        } else {
            uri = Uri.parse(args.requireField("value").requireString());
        }
        final DefaultHttpDataSource.Factory http = new DefaultHttpDataSource.Factory()
                .setUserAgent(USER_AGENT)
                .setConnectTimeoutMs(CONNECT_TIMEOUT_MS)
                .setReadTimeoutMs(READ_TIMEOUT_MS)
                .setAllowCrossProtocolRedirects(true);
        DataSource.Factory sourceFactory = http;
        if (args.requireField("kind").requireString().equals("http")) {
            final String directory = args.requireField("cacheDirectory").requireString();
            if (!directory.isEmpty()) {
                httpCache = HttpCacheModule.acquire(context, directory,
                        args.requireField("cacheBudgetBytes").requireInt64());
                // 不额外预下载：只缓存播放器实际读取的字节，原来的前向预算继续生效。
                sourceFactory = new CacheDataSource.Factory().setCache(httpCache.cache)
                        .setUpstreamDataSourceFactory(http)
                        .setFlags(CacheDataSource.FLAG_IGNORE_CACHE_ON_ERROR);
            }
        }
        // 每次 load 都会新建一个 ExoPlayer，所以 LoadControl 也每次新建 —— 预算作为会话级偏好留在
        // 本对象上（见 bufferBudgetSeconds 与 "bufferBudget" 命令），新 player 直接继承它。
        final BudgetLoadControl control = new BudgetLoadControl(secondsToMicros(bufferBudgetSeconds));
        final ExoPlayer current =
                new ExoPlayer.Builder(context, new DefaultMediaSourceFactory(sourceFactory))
                        .setLoadControl(control)
                        .build();
        player = current;
        loadControl = control;
        // 息屏/后台继续放：ExoPlayer 会自己申请唤醒锁（应用侧已声明 WAKE_LOCK 权限）。
        current.setWakeMode(C.WAKE_MODE_NETWORK);
        // 每次 load 都是新 ExoPlayer；预览角色此前 SetMuted(true)，必须在第一次 play 前
        // 关闭音频焦点管理，否则静音预热也会抢停主视频。
        current.setAudioAttributes(AUDIO_ATTRIBUTES, !muted);
        current.setHandleAudioBecomingNoisy(!muted);
        current.setVolume(muted ? 0 : (float) volume);
        current.addListener(new Player.Listener() {
            private boolean valid() {
                return !disposed && player == current;
            }
            @Override
            public void onPlaybackStateChanged(int state) {
                if (!valid())
                    return;
                if (state == Player.STATE_READY && !ready) {
                    ready = true;
                    send("ready");
                }
                if (state == Player.STATE_ENDED)
                    send("ended");
                else if (ready) {
                    completeSeek();
                    send("update");
                }
            }
            @Override
            public void onIsPlayingChanged(boolean playing) {
                if (!valid() || !ready)
                    return;
                if (playing)
                    send("playing");
                else if (!current.getPlayWhenReady() && current.getPlaybackState() != Player.STATE_ENDED)
                    send("paused");
            }
            @Override
            public void onPlaybackSuppressionReasonChanged(int reason) {
                if (valid() && reason != Player.PLAYBACK_SUPPRESSION_REASON_NONE)
                    send("interrupted");
            }
            @Override
            public void onPlayWhenReadyChanged(boolean value, int reason) {
                if (valid() && !value
                        && (reason == Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_FOCUS_LOSS
                                || reason == Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_BECOMING_NOISY))
                    send("interrupted");
            }
            @Override
            public void onRenderedFirstFrame() {
                if (valid() && surface != null) surface.firstFrameRendered(current);
            }
            @Override
            public void onVideoSizeChanged(VideoSize size) {
                if (!valid())
                    return;
                if (surface != null)
                    surface.refresh();
                if (ready)
                    send("update");
            }
            @Override
            public void onPlayerError(PlaybackException failure) {
                if (!valid())
                    return;
                String code = "unknown";
                switch (failure.errorCode) {
                    case PlaybackException.ERROR_CODE_IO_FILE_NOT_FOUND:
                        code = "notFound";
                        break;
                    case PlaybackException.ERROR_CODE_IO_NO_PERMISSION:
                        code = "permissionDenied";
                        break;
                    case PlaybackException.ERROR_CODE_IO_NETWORK_CONNECTION_FAILED:
                    case PlaybackException.ERROR_CODE_IO_NETWORK_CONNECTION_TIMEOUT:
                    case PlaybackException.ERROR_CODE_IO_BAD_HTTP_STATUS:
                        code = "network";
                        break;
                    case PlaybackException.ERROR_CODE_DECODING_FAILED:
                        code = "decode";
                        break;
                    case PlaybackException.ERROR_CODE_DECODING_FORMAT_UNSUPPORTED:
                    case PlaybackException.ERROR_CODE_PARSING_CONTAINER_UNSUPPORTED:
                        code = "unsupported";
                        break;
                }
                error(code, "The Android media engine could not play the source", Integer.toString(failure.errorCode),
                        true);
            }
        });
        if (surface != null)
            surface.attachPlayer(current);
        current.setMediaItem(MediaItem.fromUri(uri));
        current.prepare();
    }

    private void completeSeek() {
        if (seekId != 0 && player != null && player.getPlaybackState() == Player.STATE_READY) {
            send("seeked");
            seekId = 0;
        }
    }

    private void send(String kind) {
        if (disposed || player == null)
            return;
        Map<String, PlatformPayload> fields = new LinkedHashMap<>();
        long duration = player.getDuration();
        fields.put("kind", PlatformPayload.string(kind));
        fields.put("generation", PlatformPayload.int64(generation));
        fields.put("seekId", PlatformPayload.int64(seekId));
        fields.put("position", PlatformPayload.doubleValue(Math.max(0, player.getCurrentPosition()) / 1000.0));
        fields.put("duration",
                duration == C.TIME_UNSET || duration < 0 ? PlatformPayload.nullValue()
                                                         : PlatformPayload.doubleValue(duration / 1000.0));
        fields.put("seekable",
                ready ? PlatformPayload.booleanValue(player.isCurrentMediaItemSeekable() && duration != C.TIME_UNSET)
                      : PlatformPayload.nullValue());
        fields.put("audio",
                ready ? PlatformPayload.booleanValue(player.getCurrentTracks().isTypeSupported(C.TRACK_TYPE_AUDIO))
                      : PlatformPayload.nullValue());
        fields.put("video",
                ready ? PlatformPayload.booleanValue(player.getCurrentTracks().isTypeSupported(C.TRACK_TYPE_VIDEO))
                      : PlatformPayload.nullValue());
        VideoSize size = player.getVideoSize();
        fields.put("width",
                size.width > 0 ? PlatformPayload.doubleValue(size.width * (double) size.pixelWidthHeightRatio)
                               : PlatformPayload.nullValue());
        fields.put("height", size.height > 0 ? PlatformPayload.doubleValue(size.height) : PlatformPayload.nullValue());
        fields.put("buffering", PlatformPayload.booleanValue(player.getPlaybackState() == Player.STATE_BUFFERING));
        double position = Math.max(0, player.getCurrentPosition()) / 1000.0;
        double buffered = Math.max(0, player.getBufferedPosition()) / 1000.0;
        fields.put("buffered",
                PlatformPayload.list(buffered > position ? Collections.singletonList(PlatformPayload.list(
                                                                   Arrays.asList(PlatformPayload.doubleValue(position),
                                                                           PlatformPayload.doubleValue(buffered))))
                                                         : Collections.emptyList()));
        events.emit("media", PlatformPayload.object(fields));
    }

    private void error(String code, String message, String platformCode, boolean fatal) {
        Map<String, PlatformPayload> fields = new LinkedHashMap<>();
        fields.put("kind", PlatformPayload.string("error"));
        fields.put("generation", PlatformPayload.int64(generation));
        fields.put("seekId", PlatformPayload.int64(seekId));
        fields.put("code", PlatformPayload.string(code));
        fields.put("message", PlatformPayload.string("HuxerUI media: " + message));
        fields.put("platformCode", PlatformPayload.string(platformCode));
        fields.put("fatal", PlatformPayload.booleanValue(fatal));
        events.emit("media", PlatformPayload.object(fields));
    }

    /** 秒 → 微秒（ExoPlayer 的 LoadControl 用微秒）。非正数一律当「不额外限制」。 */
    private static long secondsToMicros(double seconds) {
        if (!(seconds > 0))
            return 0L;
        final double micros = seconds * 1_000_000.0;
        return micros >= Long.MAX_VALUE ? Long.MAX_VALUE : (long) micros;
    }

    private void clear() {
        ready = false;
        seekId = 0;
        ExoPlayer previous = player;
        player = null;
        if (surface != null)
            surface.attachPlayer(null);
        final HttpCacheModule.Entry previousCache = httpCache;
        httpCache = null;
        try {
            if (previous != null) previous.release();
        } finally {
            if (previousCache != null) previousCache.close();
        }
        if (reference != null) {
            reference.close();
            reference = null;
        }
    }

    @Override
    public void dispose() {
        if (disposed)
            return;
        disposed = true;
        sessions.remove(identity);
        handler.removeCallbacksAndMessages(null);
        clear();
        if (surface != null) {
            surface.session = null;
            surface = null;
        }
    }
}
