#include "cache/CacheAccess.h"

#include "cache/LyricsCache.h"
#include "cache/MediaCache.h"

namespace CacheAccess {

QString rootDir()
{
    return MediaCache::rootDir();
}

QVector<CacheEntry> listEntries(bool includeDirectorySizes)
{
    return MediaCache::listEntries(includeDirectorySizes);
}

int ignoredDirectoryCount()
{
    return MediaCache::ignoredDirectoryCount();
}

bool setPinned(const QString &cachePath, bool pinned)
{
    return MediaCache::setPinned(cachePath, pinned);
}

QVector<QString> duplicatePathsToRemove()
{
    return MediaCache::duplicateCachePathsToRemove();
}

bool removePathNow(const QString &cachePath)
{
    if (!MediaCache::isManagedCachePath(cachePath))
        return false;
    return MediaCache::removeCachePath(cachePath);
}

bool removeItemNow(const MediaItem &item, bool withLyrics, bool *lyricsOk)
{
    // 两项都要尝试：歌词删成了而正文被占用时，调用方仍应拿到正文失败的结果，
    // 并据此决定是否投递后台重试。
    const bool lyricsRemoved = withLyrics ? LyricsCache::removeForItem(item) : true;
    if (lyricsOk != nullptr)
        *lyricsOk = lyricsRemoved;
    return MediaCache::removeForItem(item);
}

bool removeLyricsNow(const MediaItem &item)
{
    return LyricsCache::removeForItem(item);
}

QString completeFileForItem(const MediaItem &item, const QUrl &preResolutionUrl)
{
    return MediaCache::completeFileForItem(item, preResolutionUrl);
}

QString partialFileForItem(const MediaItem &item, const QUrl &preResolutionUrl)
{
    return MediaCache::partialFileForItem(item, preResolutionUrl);
}

bool hlsTrackSeedForItem(const MediaItem &item, CacheHlsTrackSeed *seed,
                         const QUrl &preResolutionUrl)
{
    return MediaCache::hlsTrackSeedForItem(item, seed, preResolutionUrl);
}

} // namespace CacheAccess
