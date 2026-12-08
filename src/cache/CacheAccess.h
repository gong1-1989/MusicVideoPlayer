#ifndef CACHEACCESS_H
#define CACHEACCESS_H

#include "cache/CacheTypes.h"
#include "media/MediaItem.h"

#include <QString>
#include <QUrl>
#include <QVector>

/// 界面层访问缓存的唯一入口。
///
/// 之前界面直接包含 `cache/MediaCache.h` 与 `cache/LyricsCache.h`：缓存实现
/// （目录布局、旁车 JSON、置顶标记、条目身份推导）一旦改动，整个界面层都要重编，
/// 界面也很容易绕过缓存层自己拼路径。这里把界面真正需要的操作收成一组
/// 语义化函数：查目录、列条目、置顶、算重复副本、同步删一条/删一条目、
/// 查完整缓存与 HLS 续传前缀。实现细节仍全部留在 `MediaCache` / `LyricsCache`，
/// 这里不做任何额外逻辑，只做转发与组合。
/// @note 递归删除等重活不走这里，界面统一投递 `CacheIoService` 的后台队列
///       （`removeCaches` / `removePaths`），避免在界面线程等磁盘。
namespace CacheAccess {

/// 缓存根目录。
QString rootDir();
/// 扫描缓存根，返回可展示条目；`includeDirectorySizes = false` 时不递归统计
/// 影视条目目录（界面随后交给后台线程补算体积）。
QVector<CacheEntry> listEntries(bool includeDirectorySizes = false);
/// 缓存根下存在但不可识别为缓存的目录数量，用于解释"目录数 > 条目数"。
int ignoredDirectoryCount();
/// 置顶/取消置顶一条缓存。
bool setPinned(const QString &cachePath, bool pinned);
/// 计算可安全删除的重复影视缓存副本（只规划，不删除）。
QVector<QString> duplicatePathsToRemove();
/// 按正文路径同步删一条缓存；被播放占用或路径不受管理时返回 false，
/// 调用方应改走 CacheIoService 的后台重试。
bool removePathNow(const QString &cachePath);
/// 同步删掉一个条目的缓存；`withLyrics` 为真时连歌词缓存一起删。
/// @param lyricsOk 可选输出：歌词缓存是否删成功（正文结果由返回值给出）。
bool removeItemNow(const MediaItem &item, bool withLyrics, bool *lyricsOk = nullptr);
/// 只删歌词缓存（单文件、几十 KB，不值得为它投递后台线程）。
bool removeLyricsNow(const MediaItem &item);
/// 条目已完成的缓存正文路径；没有完整缓存时返回空。
QString completeFileForItem(const MediaItem &item, const QUrl &preResolutionUrl = QUrl());
/// 条目有部分数据但未完成时的缓存正文路径；已完成或没有数据时返回空。
QString partialFileForItem(const MediaItem &item, const QUrl &preResolutionUrl = QUrl());
/// 读取 HLS 影视播放缓存的视频轨续传现场，供手动下载复用已完成分片。
bool hlsTrackSeedForItem(const MediaItem &item, CacheHlsTrackSeed *seed,
                         const QUrl &preResolutionUrl = QUrl());

} // namespace CacheAccess

#endif // CACHEACCESS_H
