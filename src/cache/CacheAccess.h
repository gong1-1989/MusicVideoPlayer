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
/// 按正文路径同步删一条缓存；被播放占用、正在缓存写入或路径不受管理时返回
/// false，调用方应改走 CacheIoService 的后台重试。
/// @param force 用户在缓存中心明确点“删除选中”时为 true，忽略置顶标记；
///        其余自动清理传 false。
bool removePathNow(const QString &cachePath, bool force = false);
/// 该正文是否正被播放器读取，或正被后台 HLS 构建器（播放/下载）写入。
/// 界面只用来区分“暂时删不掉”和“真的删失败”，删除本身仍由缓存层判断。
bool isPathBusy(const QString &cachePath);
/// 条目已完成的缓存正文路径；没有完整缓存时返回空。
QString completeFileForItem(const MediaItem &item, const QUrl &preResolutionUrl = QUrl());
/// 条目有部分数据但未完成时的缓存正文路径；已完成或没有数据时返回空。
QString partialFileForItem(const MediaItem &item, const QUrl &preResolutionUrl = QUrl());
/// 读取 HLS 影视播放缓存的视频轨续传现场，供手动下载复用已完成分片。
bool hlsTrackSeedForItem(const MediaItem &item, CacheHlsTrackSeed *seed,
                         const QUrl &preResolutionUrl = QUrl());

} // namespace CacheAccess

#endif // CACHEACCESS_H
