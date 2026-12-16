package org.huxerui.lib.media;

import android.content.Context;

import androidx.media3.common.util.UnstableApi;
import androidx.media3.database.StandaloneDatabaseProvider;
import androidx.media3.datasource.DataSource;
import androidx.media3.datasource.cache.CacheDataSource;
import androidx.media3.datasource.cache.LeastRecentlyUsedCacheEvictor;
import androidx.media3.datasource.cache.SimpleCache;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;

@UnstableApi
final class MediaCacheStore {
    private static final Map<String, SimpleCache> caches = new HashMap<>();

    private MediaCacheStore() {}

    static File resolveDirectory(Context context, String directory) {
        File dir = (directory == null || directory.isEmpty())
                ? new File(context.getCacheDir(), "huxerui-media-cache")
                : new File(directory);
        if (!dir.exists()) {
            dir.mkdirs();
        }
        try {
            return dir.getCanonicalFile();
        } catch (IOException ignored) {
            return dir.getAbsoluteFile();
        }
    }

    static synchronized SimpleCache acquire(Context context, String directory, long maxBytes) {
        File dir = resolveDirectory(context, directory);
        String key = dir.getAbsolutePath();
        SimpleCache existing = caches.get(key);
        if (existing != null) {
            return existing;
        }
        long budget = maxBytes > 0 ? maxBytes : 256L * 1024L * 1024L;
        SimpleCache created = new SimpleCache(
                dir, new LeastRecentlyUsedCacheEvictor(budget),
                new StandaloneDatabaseProvider(context.getApplicationContext()));
        caches.put(key, created);
        return created;
    }

    static CacheDataSource.Factory createCacheDataSourceFactory(SimpleCache cache, DataSource.Factory upstream) {
        return new CacheDataSource.Factory()
                .setCache(cache)
                .setUpstreamDataSourceFactory(upstream)
                .setFlags(CacheDataSource.FLAG_IGNORE_CACHE_ON_ERROR);
    }

    static void evict(SimpleCache cache, String cacheKey) {
        if (cache == null || cacheKey == null || cacheKey.isEmpty()) {
            return;
        }
        cache.removeResource(cacheKey);
        String prefix = cacheKey + "|";
        for (String existing : new ArrayList<>(cache.getKeys())) {
            if (existing.startsWith(prefix)) {
                cache.removeResource(existing);
            }
        }
    }

    static void clear(SimpleCache cache) {
        if (cache == null) {
            return;
        }
        for (String key : new ArrayList<>(cache.getKeys())) {
            cache.removeResource(key);
        }
    }

    static long usageBytes(SimpleCache cache) {
        return cache == null ? 0L : cache.getCacheSpace();
    }
}
