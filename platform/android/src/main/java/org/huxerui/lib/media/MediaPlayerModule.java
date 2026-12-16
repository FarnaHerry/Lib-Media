package org.huxerui.lib.media;

import android.content.Context;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.view.Surface;

import androidx.media3.common.AudioAttributes;
import androidx.media3.common.C;
import androidx.media3.common.MediaItem;
import androidx.media3.common.PlaybackException;
import androidx.media3.common.PlaybackParameters;
import androidx.media3.common.Player;
import androidx.media3.common.VideoSize;
import androidx.media3.common.util.UnstableApi;
import androidx.media3.datasource.DataSource;
import androidx.media3.datasource.DefaultDataSource;
import androidx.media3.datasource.DefaultHttpDataSource;
import androidx.media3.datasource.HttpDataSource;
import androidx.media3.datasource.cache.SimpleCache;
import androidx.media3.exoplayer.DefaultLoadControl;
import androidx.media3.exoplayer.ExoPlayer;
import androidx.media3.exoplayer.SeekParameters;
import androidx.media3.exoplayer.source.DefaultMediaSourceFactory;
import androidx.media3.exoplayer.source.MediaSource;

import org.huxerui.HuxerUIFileReference;
import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.PlatformPayload;

import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;

@UnstableApi
public final class MediaPlayerModule implements HuxerUIPlatformModule {
    private static final int HTTP_CONNECT_TIMEOUT_MS = 15_000;
    private static final int HTTP_READ_TIMEOUT_MS = 20_000;

    private final Context context;
    private final HuxerUIPlatformChannel.Events events;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final DynamicHttpDataSourceFactory httpFactory = new DynamicHttpDataSourceFactory();

    private long identity;
    private long generation;
    private long seekId;
    private boolean seekPending;
    private boolean ready;
    private boolean disposed;
    private boolean playIntent;
    private double volume = 1.0;
    private boolean muted;
    private double playbackRate = 1.0;
    private String bufferProfile = "default";
    private String audioPolicy = "exclusiveWhenAudible";
    private String cacheDir;
    private long cacheMaxBytes;
    private boolean currentAudioFocus;
    private HuxerUIFileReference reference;
    private ExoPlayer player;
    private DefaultMediaSourceFactory directSourceFactory;
    private DefaultMediaSourceFactory cachedSourceFactory;
    private Surface videoSurface;

    private static final class DynamicHttpDataSourceFactory implements HttpDataSource.Factory {
        private final DefaultHttpDataSource.Factory base = new DefaultHttpDataSource.Factory()
                .setAllowCrossProtocolRedirects(true)
                .setConnectTimeoutMs(HTTP_CONNECT_TIMEOUT_MS)
                .setReadTimeoutMs(HTTP_READ_TIMEOUT_MS);
        private volatile Map<String, String> headers = Collections.emptyMap();

        void setHeaders(Map<String, String> next) {
            headers = next == null ? Collections.emptyMap() : new HashMap<>(next);
        }

        @Override
        public HttpDataSource createDataSource() {
            HttpDataSource source = base.createDataSource();
            source.clearAllRequestProperties();
            for (Map.Entry<String, String> entry : headers.entrySet()) {
                source.setRequestProperty(entry.getKey(), entry.getValue());
            }
            return source;
        }

        @Override
        public HttpDataSource.Factory setDefaultRequestProperties(Map<String, String> defaultRequestProperties) {
            setHeaders(defaultRequestProperties);
            return this;
        }
    }

    public static final class Factory implements HuxerUIPlatformModule.Factory {
        public Factory() {}

        @Override
        public HuxerUIPlatformModule create(
                Context context, PlatformPayload options, HuxerUIPlatformChannel.Events events) {
            return new MediaPlayerModule(context, events);
        }
    }

    private MediaPlayerModule(Context context, HuxerUIPlatformChannel.Events events) {
        this.context = context.getApplicationContext();
        this.events = events;
    }

    private static native Surface nativeAttachSurface(long identity, int width, int height);

    private static native void nativeResizeSurface(long identity, int width, int height);

    @Override
    public HuxerUIPlatformChannel.Cancellation invoke(
            String method, PlatformPayload args, HuxerUIPlatformChannel.Result result) {
        if (disposed) {
            result.fail("media/disposed", "HuxerUI media session is disposed", PlatformPayload.nullValue());
            return null;
        }
        long commandGeneration = args.requireField("generation").requireInt64();
        boolean ignoresGeneration = method.equals("initialize") || method.equals("prepare") || method.equals("volume")
                || method.equals("rate") || method.equals("audioPolicy");
        if (!ignoresGeneration && commandGeneration != generation) {
            result.complete(PlatformPayload.nullValue());
            return null;
        }
        try {
            switch (method) {
                case "initialize":
                    initialize(args);
                    break;
                case "prepare":
                    prepare(args, commandGeneration);
                    break;
                case "clear":
                    clearSource();
                    break;
                case "play":
                    playIntent = true;
                    syncAudioAttributes();
                    if (player != null) {
                        player.play();
                    }
                    break;
                case "pause":
                    playIntent = false;
                    if (player != null) {
                        player.pause();
                        syncAudioAttributes();
                        send("paused");
                    }
                    break;
                case "seek":
                    seek(args);
                    break;
                case "volume":
                    volume = args.requireField("volume").requireDouble();
                    muted = args.requireField("muted").requireBoolean();
                    if (player != null) {
                        player.setVolume(muted ? 0.0f : (float) volume);
                        syncAudioAttributes();
                    }
                    break;
                case "rate":
                    playbackRate = args.requireField("rate").requireDouble();
                    if (player != null) {
                        player.setPlaybackParameters(new PlaybackParameters((float) playbackRate));
                    }
                    break;
                case "audioPolicy":
                    audioPolicy = args.requireField("audioPolicy").requireString();
                    syncAudioAttributes();
                    break;
                case "poll":
                    if (ready) {
                        send("update");
                    }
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
        }
        return null;
    }

    private void initialize(PlatformPayload args) {
        identity = args.requireField("identity").requireInt64();
        bufferProfile = args.requireField("bufferProfile").requireString();
        audioPolicy = args.requireField("audioPolicy").requireString();
        PlatformPayload dirField = args.requireField("cacheDir");
        PlatformPayload maxField = args.requireField("cacheMaxBytes");
        if (!dirField.isNull()) {
            cacheDir = dirField.requireString();
            cacheMaxBytes = maxField.isNull() ? 256L * 1024L * 1024L : maxField.requireInt64();
        }
    }

    private void ensurePlayer() {
        if (player != null) {
            return;
        }
        DataSource.Factory upstream = new DefaultDataSource.Factory(context, httpFactory);
        directSourceFactory = new DefaultMediaSourceFactory(upstream);
        if (cacheDir != null && !cacheDir.isEmpty()) {
            SimpleCache cache = MediaCacheStore.acquire(context, cacheDir, cacheMaxBytes);
            cachedSourceFactory = new DefaultMediaSourceFactory(
                    MediaCacheStore.createCacheDataSourceFactory(cache, upstream));
        }

        ExoPlayer.Builder builder = new ExoPlayer.Builder(context, directSourceFactory);
        if ("fastStart".equals(bufferProfile)) {
            DefaultLoadControl loadControl = new DefaultLoadControl.Builder()
                    .setBufferDurationsMs(15_000, 30_000, 500, 1_500)
                    .build();
            builder.setLoadControl(loadControl);
        }
        final ExoPlayer created = builder.build();
        player = created;
        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(C.USAGE_MEDIA)
                .setContentType(C.AUDIO_CONTENT_TYPE_MOVIE)
                .build();
        currentAudioFocus = false;
        created.setAudioAttributes(attrs, false);
        created.setHandleAudioBecomingNoisy(true);
        created.setVolume(muted ? 0.0f : (float) volume);
        created.setPlaybackParameters(new PlaybackParameters((float) playbackRate));
        videoSurface = nativeAttachSurface(identity, 16, 16);
        if (videoSurface != null) {
            created.setVideoSurface(videoSurface);
        }
        created.addListener(new Player.Listener() {
            private boolean valid() {
                return !disposed && player == created;
            }

            @Override
            public void onPlaybackStateChanged(int state) {
                if (!valid()) {
                    return;
                }
                if (state == Player.STATE_READY && !ready) {
                    ready = true;
                    send("ready");
                    if (created.isPlaying()) {
                        send("playing");
                    }
                }
                if (state == Player.STATE_ENDED) {
                    playIntent = false;
                    syncAudioAttributes();
                    send("ended");
                } else if (ready) {
                    if (state == Player.STATE_READY && seekPending) {
                        completeSeek();
                    }
                    send("update");
                }
            }

            @Override
            public void onPositionDiscontinuity(
                    Player.PositionInfo oldPosition, Player.PositionInfo newPosition, int reason) {
                if (!valid()) {
                    return;
                }
                if (seekPending && reason == Player.DISCONTINUITY_REASON_SEEK) {
                    if (created.getPlaybackState() == Player.STATE_READY) {
                        completeSeek();
                    }
                }
            }

            @Override
            public void onIsPlayingChanged(boolean playing) {
                if (!valid() || !ready) {
                    return;
                }
                if (playing) {
                    send("playing");
                } else if (!created.getPlayWhenReady() && created.getPlaybackState() != Player.STATE_ENDED) {
                    send("paused");
                }
            }

            @Override
            public void onPlaybackSuppressionReasonChanged(int reason) {
                if (valid() && reason != Player.PLAYBACK_SUPPRESSION_REASON_NONE) {
                    send("interrupted");
                }
            }

            @Override
            public void onPlayWhenReadyChanged(boolean value, int reason) {
                if (valid() && !value
                        && (reason == Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_FOCUS_LOSS
                                || reason == Player.PLAY_WHEN_READY_CHANGE_REASON_AUDIO_BECOMING_NOISY)) {
                    send("interrupted");
                }
            }

            @Override
            public void onRenderedFirstFrame() {
                if (valid()) {
                    send("firstFrame");
                }
            }

            @Override
            public void onVideoSizeChanged(VideoSize size) {
                if (!valid()) {
                    return;
                }
                if (size.width > 0 && size.height > 0) {
                    nativeResizeSurface(identity, size.width, size.height);
                }
                if (ready) {
                    send("update");
                }
            }

            @Override
            public void onPlayerError(PlaybackException failure) {
                if (!valid()) {
                    return;
                }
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
                    case PlaybackException.ERROR_CODE_IO_UNSPECIFIED:
                    case PlaybackException.ERROR_CODE_IO_CLEARTEXT_NOT_PERMITTED:
                    case PlaybackException.ERROR_CODE_TIMEOUT:
                        code = "network";
                        break;
                    case PlaybackException.ERROR_CODE_DECODING_FAILED:
                    case PlaybackException.ERROR_CODE_DECODER_INIT_FAILED:
                    case PlaybackException.ERROR_CODE_DECODER_QUERY_FAILED:
                        code = "decode";
                        break;
                    case PlaybackException.ERROR_CODE_DECODING_FORMAT_UNSUPPORTED:
                    case PlaybackException.ERROR_CODE_PARSING_CONTAINER_UNSUPPORTED:
                        code = "unsupported";
                        break;
                    default:
                        break;
                }
                error(code, "The Android media engine could not play the source",
                        failure.getErrorCodeName() + "(" + failure.errorCode + ")", true);
            }
        });
    }

    private void syncAudioAttributes() {
        if (player == null) {
            return;
        }
        boolean wantFocus = "exclusiveWhenAudible".equals(audioPolicy) && playIntent && !muted && volume > 0.0;
        if (wantFocus == currentAudioFocus) {
            return;
        }
        currentAudioFocus = wantFocus;
        AudioAttributes attrs = new AudioAttributes.Builder()
                .setUsage(C.USAGE_MEDIA)
                .setContentType(C.AUDIO_CONTENT_TYPE_MOVIE)
                .build();
        player.setAudioAttributes(attrs, wantFocus);
    }

    private void prepare(PlatformPayload args, long nextGeneration) {
        ensurePlayer();
        clearSource();
        generation = nextGeneration;
        playIntent = false;
        syncAudioAttributes();

        Map<String, String> headers = new HashMap<>();
        for (Map.Entry<String, PlatformPayload> entry : args.requireField("headers").fields().entrySet()) {
            headers.put(entry.getKey(), entry.getValue().requireString());
        }
        httpFactory.setHeaders(headers);

        String kind = args.requireField("kind").requireString();
        Uri uri;
        if ("reference".equals(kind)) {
            reference = args.requireField("value").requireFileReference();
            uri = reference.uri();
        } else {
            uri = Uri.parse(args.requireField("value").requireString());
        }

        String cacheKey = args.requireField("cacheKey").requireString();
        String mimeType = args.requireField("mimeType").requireString();
        double startPosition = args.requireField("startPosition").requireDouble();
        boolean useCache = args.requireField("useCache").requireBoolean();

        MediaItem.Builder itemBuilder = new MediaItem.Builder().setUri(uri);
        if (!cacheKey.isEmpty()) {
            itemBuilder.setCustomCacheKey(cacheKey);
        }
        if (!mimeType.isEmpty()) {
            itemBuilder.setMimeType(mimeType);
        }
        MediaItem item = itemBuilder.build();
        DefaultMediaSourceFactory factory =
                ("http".equals(kind) && useCache && cachedSourceFactory != null) ? cachedSourceFactory : directSourceFactory;
        MediaSource mediaSource = factory.createMediaSource(item);
        long startMs = Math.max(0L, Math.round(startPosition * 1000.0));
        player.setPlayWhenReady(false);
        player.setMediaSource(mediaSource, startMs);
        player.prepare();
    }

    private void seek(PlatformPayload args) {
        if (player == null) {
            return;
        }
        seekId = args.requireField("seekId").requireInt64();
        double milliseconds = args.requireField("position").requireDouble() * 1000.0;
        if (milliseconds > Long.MAX_VALUE) {
            error("seekFailed", "Seek exceeds the platform range", "", false);
            return;
        }
        String mode = args.requireField("mode").requireString();
        if ("fast".equals(mode)) {
            player.setSeekParameters(SeekParameters.CLOSEST_SYNC);
        } else if ("exact".equals(mode)) {
            player.setSeekParameters(SeekParameters.EXACT);
        } else {
            player.setSeekParameters(SeekParameters.DEFAULT);
        }
        long targetMs = (long) milliseconds;
        boolean samePositionReady =
                player.getPlaybackState() == Player.STATE_READY && Math.abs(player.getCurrentPosition() - targetMs) < 10L;
        seekPending = true;
        player.seekTo(targetMs);
        if (samePositionReady) {
            final ExoPlayer current = player;
            final long expectedSeekId = seekId;
            handler.post(() -> {
                if (player == current && !disposed && seekPending && seekId == expectedSeekId
                        && current.getPlaybackState() == Player.STATE_READY) {
                    completeSeek();
                }
            });
        }
    }

    private void completeSeek() {
        if (seekPending && seekId != 0 && player != null && player.getPlaybackState() == Player.STATE_READY) {
            seekPending = false;
            send("seeked");
            seekId = 0;
        }
    }

    private void send(String kind) {
        if (disposed || player == null) {
            return;
        }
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

    private void clearSource() {
        ready = false;
        seekId = 0;
        seekPending = false;
        playIntent = false;
        if (player != null) {
            player.stop();
            player.clearMediaItems();
            syncAudioAttributes();
        }
        if (reference != null) {
            reference.close();
            reference = null;
        }
    }

    @Override
    public void dispose() {
        if (disposed) {
            return;
        }
        disposed = true;
        handler.removeCallbacksAndMessages(null);
        clearSource();
        if (player != null) {
            player.clearVideoSurface();
            player.release();
            player = null;
        }
        if (videoSurface != null) {
            videoSurface.release();
            videoSurface = null;
        }
    }
}
