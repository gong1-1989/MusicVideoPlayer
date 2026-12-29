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

bool removePathNow(const QString &cachePath, bool force)
{
    if (!MediaCache::isManagedCachePath(cachePath))
        return false;
    return MediaCache::removeCachePath(cachePath, force);
}

bool isPathBusy(const QString &cachePath)
{
    return MediaCache::isActivePlaybackPath(cachePath);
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
