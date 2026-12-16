package org.huxerui.lib.media;

import android.content.Context;
import android.net.Uri;

import androidx.media3.common.MediaItem;
import androidx.media3.common.MimeTypes;
import androidx.media3.common.StreamKey;
import androidx.media3.common.util.UnstableApi;
import androidx.media3.datasource.DataSpec;
import androidx.media3.datasource.DefaultHttpDataSource;
import androidx.media3.datasource.cache.CacheDataSource;
import androidx.media3.datasource.cache.CacheWriter;
import androidx.media3.datasource.cache.SimpleCache;
import androidx.media3.exoplayer.hls.offline.HlsDownloader;

import java.io.File;
import java.io.InterruptedIOException;
import java.util.Collections;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.atomic.AtomicBoolean;

@UnstableApi
public final class MediaCacheModule {
    private static final int HTTP_CONNECT_TIMEOUT_MS = 15_000;
    private static final int HTTP_READ_TIMEOUT_MS = 20_000;
    private static final ExecutorService executor = Executors.newCachedThreadPool();
    private static final Map<Long, PrefetchJob> activeJobs = new ConcurrentHashMap<>();

    private static final class PrefetchJob {
        final AtomicBoolean cancelled = new AtomicBoolean(false);
        volatile Future<?> future;
        volatile HlsDownloader hlsDownloader;

        void cancel() {
            cancelled.set(true);
            HlsDownloader downloader = hlsDownloader;
            if (downloader != null) {
                downloader.cancel();
            }
            Future<?> running = future;
            if (running != null) {
                running.cancel(true);
            }
        }
    }

    private MediaCacheModule() {}

    private static native void nativeOnPrefetchProgress(long taskId, long cachedBytes, long totalBytes);

    private static native void nativeOnPrefetchComplete(
            long taskId, String errorCode, String message, String platformCode);

    public static String open(Context context, String directory, long maxBytes) {
        File dir = MediaCacheStore.resolveDirectory(context, directory);
        MediaCacheStore.acquire(context, dir.getAbsolutePath(), maxBytes);
        return dir.getAbsolutePath();
    }

    public static void evict(Context context, String directory, long maxBytes, String cacheKey) {
        SimpleCache cache = MediaCacheStore.acquire(context, directory, maxBytes);
        MediaCacheStore.evict(cache, cacheKey);
    }

    public static void clear(Context context, String directory, long maxBytes) {
        SimpleCache cache = MediaCacheStore.acquire(context, directory, maxBytes);
        MediaCacheStore.clear(cache);
    }

    public static long usageBytes(Context context, String directory, long maxBytes) {
        SimpleCache cache = MediaCacheStore.acquire(context, directory, maxBytes);
        return MediaCacheStore.usageBytes(cache);
    }

    private static boolean isHls(String url, String mimeType) {
        if (mimeType != null && mimeType.toLowerCase(Locale.ROOT).contains("mpegurl")) {
            return true;
        }
        if (url == null) {
            return false;
        }
        String path = url;
        int q = path.indexOf('?');
        if (q >= 0) {
            path = path.substring(0, q);
        }
        int h = path.indexOf('#');
        if (h >= 0) {
            path = path.substring(0, h);
        }
        String lower = path.toLowerCase(Locale.ROOT);
        return lower.endsWith(".m3u8") || lower.endsWith(".m3u");
    }

    public static void startPrefetch(Context context, String directory, long maxCacheBytes, long taskId, String url,
            String cacheKey, String mimeType, String[] headerNames, String[] headerValues, long prefetchBytes) {
        final PrefetchJob job = new PrefetchJob();
        activeJobs.put(taskId, job);
        final Context appContext = context.getApplicationContext();
        job.future = executor.submit(() -> {
            try {
                SimpleCache cache = MediaCacheStore.acquire(appContext, directory, maxCacheBytes);
                Map<String, String> headers = new HashMap<>();
                if (headerNames != null && headerValues != null) {
                    int count = Math.min(headerNames.length, headerValues.length);
                    for (int i = 0; i < count; ++i) {
                        headers.put(headerNames[i], headerValues[i]);
                    }
                }
                DefaultHttpDataSource.Factory httpFactory = new DefaultHttpDataSource.Factory()
                        .setAllowCrossProtocolRedirects(true)
                        .setConnectTimeoutMs(HTTP_CONNECT_TIMEOUT_MS)
                        .setReadTimeoutMs(HTTP_READ_TIMEOUT_MS);
                if (!headers.isEmpty()) {
                    httpFactory.setDefaultRequestProperties(headers);
                }
                CacheDataSource.Factory cacheFactory = MediaCacheStore.createCacheDataSourceFactory(cache, httpFactory);
                String effectiveKey = (cacheKey != null && !cacheKey.isEmpty()) ? cacheKey : url;

                if (isHls(url, mimeType)) {
                    MediaItem.Builder itemBuilder = new MediaItem.Builder()
                            .setUri(Uri.parse(url))
                            .setCustomCacheKey(effectiveKey)
                            .setMimeType(MimeTypes.APPLICATION_M3U8)
                            .setStreamKeys(Collections.singletonList(new StreamKey(0, 0)));
                    HlsDownloader downloader = new HlsDownloader(itemBuilder.build(), cacheFactory);
                    job.hlsDownloader = downloader;
                    final AtomicBoolean budgetReached = new AtomicBoolean(false);
                    try {
                        downloader.download((contentLength, bytesDownloaded, percentDownloaded) -> {
                            nativeOnPrefetchProgress(taskId, bytesDownloaded, prefetchBytes);
                            if (bytesDownloaded >= prefetchBytes) {
                                budgetReached.set(true);
                                downloader.cancel();
                            } else if (job.cancelled.get()) {
                                downloader.cancel();
                            }
                        });
                    } catch (InterruptedException | InterruptedIOException interrupted) {
                        if (!budgetReached.get() && !job.cancelled.get()) {
                            throw interrupted;
                        }
                    }
                } else {
                    CacheDataSource dataSource = cacheFactory.createDataSourceForDownloading();
                    DataSpec spec = new DataSpec.Builder()
                            .setUri(Uri.parse(url))
                            .setPosition(0)
                            .setLength(prefetchBytes)
                            .setKey(effectiveKey)
                            .build();
                    CacheWriter writer = new CacheWriter(
                            dataSource, spec, null, (requestLength, bytesCached, newBytesCached) -> {
                                long total = requestLength > 0 ? Math.min(requestLength, prefetchBytes) : prefetchBytes;
                                nativeOnPrefetchProgress(taskId, bytesCached, total);
                            });
                    writer.cache();
                }

                if (!job.cancelled.get()) {
                    nativeOnPrefetchComplete(taskId, null, null, null);
                }
            } catch (Exception error) {
                if (!job.cancelled.get()) {
                    nativeOnPrefetchComplete(taskId, "network",
                            error.getMessage() != null ? error.getMessage() : "Android media prefetch failed",
                            error.getClass().getSimpleName());
                }
            } finally {
                activeJobs.remove(taskId);
            }
        });
    }

    public static void cancelPrefetch(long taskId) {
        PrefetchJob job = activeJobs.remove(taskId);
        if (job != null) {
            job.cancel();
        }
    }
}
