#ifndef MEDIACACHE_H
#define MEDIACACHE_H

#include "media/MediaItem.h"

#include <QByteArray>
#include <QString>
#include <QUrl>
#include <QVector>

/// 在线条目的整段磁盘缓存。
///
/// 布局由用户直接管理：
/// - 音乐：`media-cache/<条目名>`，一个条目一个文件；
/// - 影视：`media-cache/<条目名>/media`，一个条目一个文件夹；
/// - 正文一律不带后缀，真实扩展名记录在紧邻的 `<正文>.json` 里。
/// 同名条目按 `(2)`、`(3)` 自动区分，条目身份也记在 JSON 中，避免张冠李戴。
/// HLS 播放列表本身不是单文件：HlsCacheBuilder 在播放时后台下载全部分片，
/// 合并后无损转封装成无后缀 MP4，并把真实扩展名写成 ".mp4"。
namespace MediaCache {

struct State
{
    QString identity;
    /// 影视条目的稳定缓存键。旧缓存没有该字段时为空，读取端回落到 identity。
    QString cacheKey;
    QUrl url;
    QString contentType;
    /// 带点的小写扩展名，例如 ".mp3"；仅用于下载时给目标文件命名。
    QString extension;
    qint64 totalBytes = -1;
    bool complete = false;
    qint64 updatedAtMs = 0;
};

/// HLS 播放缓存里可用于“下载续传”的视频轨现场。
/// 下载入口只复用已完成分片的前缀，下载任务重新解析播放列表后还会用
/// fingerprint 校验是不是同一份分片结构；不一致时丢弃这段种子重新下载。
struct HlsTrackSeed
{
    /// 条目在 media-cache 中的正文路径，用于下载完成后清理整条播放缓存。
    QString bodyPath;
    /// 轨道固定目标路径（media.ts / media.mp4）。
    QString trackPath;
    /// 实际可复制的数据文件：未完成时是 `.mvpdownload`，完成时是轨道本体。
    QString dataPath;
    qint64 bytes = 0;
    int segmentIndex = 0;
    int segmentCount = 0;
    QString fingerprint;
    bool completed = false;
};

/// 缓存中心展示用的只读条目快照。
/// @note bodyPath 是删除、置顶和播放占用判断使用的精确正文路径；
///       影视条目的目录总占用另记在 bytes 中，bodyBytes 只统计正文本身。
struct Entry
{
    QString bodyPath;
    QString displayName;
    QString title;
    QString artist;
    QString sourceId;
    QString identity;
    /// 影视条目的稳定缓存键；音乐为空。用于合并同集的不同线路副本。
    QString cacheKey;
    QUrl url;
    MediaType type = MediaType::Music;
    QString extension;
    qint64 bytes = 0;
    qint64 bodyBytes = 0;
    qint64 totalBytes = -1;
    qint64 updatedAtMs = 0;
    bool complete = false;
    bool partial = false;
    bool damaged = false;
    bool active = false;
    bool pinned = false;
    bool hls = false;
    bool metadataMissing = false;
};

QString rootDir();
/// 条目在缓存目录里的安全基础名（不含 (2)/(3) 冲突后缀）。
/// 歌词缓存等旁车缓存复用它，保证同一首歌在音乐缓存和歌词缓存里名字一致。
QString entryBaseName(const MediaItem &item);
/// 缓存归属身份。不能直接用 mediaIdentity：在线直链的查询串里常常才是
/// 真正的歌曲/视频 id，而 mediaIdentity 为了去重会把查询串整个丢掉。
QString cacheIdentity(const MediaItem &item);
/// 影视条目的稳定缓存键：来源 + 年份 + 规范化剧名 + 集号。
/// @note 同一集换线路后 webUrl/直链会变，identity 也会变；缓存目录不能跟着
///       换新名字，否则同一集会生成 “ (2)”“ (3)” 副本。音乐和无来源标识的
///       条目返回空，退回原有 identity，避免同名不同内容被误合并。
QString videoCacheKey(const MediaItem &item);
/// 解析前地址对应的缓存身份；网页播放页解析换了 URL 后，缓存正文仍按
/// 原始条目身份写入，流代理续写时必须用这个身份才能接上原缓存目录。
QString cacheIdentityForItem(const MediaItem &item,
                             const QUrl &preResolutionUrl);
/// 条目缓存正文所在的目录（音乐为缓存根，影视为条目文件夹）。
QString directoryForItem(const MediaItem &item);
/// 条目对应的缓存正文路径；正文不带后缀。
QString filePathForItem(const MediaItem &item);
QString metaPathForFile(const QString &cachePath);
/// 未完成 HLS 缓存的归属标记：正文旁车 JSON 只在完成后写入，退出时还没有
/// 完成元数据；没有这个标记，下次会因目录非空而错误跳到 " (2)" 新目录。
QString partialStatePathForFile(const QString &cachePath);
bool writePartialIdentity(const QString &cachePath, const QString &identity,
                          const QString &cacheKey = QString());
QString readPartialIdentity(const QString &cachePath);
/// 读取未完成缓存里的稳定键；旧标记没有该字段时返回空。
QString readPartialCacheKey(const QString &cachePath);
bool removePartialIdentity(const QString &cachePath);
/// 缓存中心的置顶/保留标记文件：`<正文>.pin`。标记只影响展示和后续清理策略，
/// 不改变缓存正文或旁车 JSON 的格式。
QString pinPathForFile(const QString &cachePath);
bool isPinned(const QString &cachePath);
bool setPinned(const QString &cachePath, bool pinned);

/// 缓存目录整棵树的统计结果，供诊断包导出与界面汇总使用。
/// @note 统计一次遍历完成，语义与旧版 DiagnosticsDialog 内联实现一致：
///       根目录下所有文件（含隐藏）计入 files/totalBytes；按文件名后缀区分
///       完成标记、未完成标记与续传标记。
struct TreeStats
{
    qint64 totalBytes = 0;
    int files = 0;
    int completeMarkers = 0;
    int partialMarkers = 0;
    int resumeMarkers = 0;
};

/// 递归统计单个条目目录的磁盘占用（影视条目含分片与续传状态）。
/// @note 会对整棵子树逐个 stat，影视条目有上千分片时不能在界面线程调用。
qint64 directoryBytes(const QString &path);

/// 在任意线程统计缓存根目录的 TreeStats；只读、不创建目录。
TreeStats scanTree(const QString &root);

/// 扫描 media-cache 根目录，返回当前可展示的全部条目。
/// @note 只读扫描，不触发旧缓存迁移，不修改任何缓存文件；按最后使用/写入时间倒序。
///       正文缺失但旁车/未完成标记仍在的条目也会返回，便于缓存中心清理孤儿。
/// @param includeDirectorySizes 影视条目是否在扫描时递归统计目录占用。
///        传 false 时 Entry::bytes 为 0，界面随后把目录体积交给后台线程补算，
///        避免条目一多就整页卡在 QDirIterator 上；"完整性/占用"判断不依赖该值
///        （那些字段用 bodyBytes/totalBytes）。
QVector<Entry> listEntries(bool includeDirectorySizes = true);

/// 缓存根目录下存在但不是可识别缓存的目录数量。
/// @note listEntries() 只返回带 media/旁车/续传标记的目录；界面必须把这个
///       差额说明出来，否则用户会把“目录 32 个、条目 28 条”当成数据丢失。
int ignoredDirectoryCount();
/// 计算可安全删除的重复影视缓存副本（同剧同集只保留一份）。
/// @return 待删除的正文路径集合；调用方确认后再逐条 removeCachePath()。
/// @note 只做规划，不删除任何文件。保留顺序：完整优先、占用字节更大、
///       更新时间更近；正在播放的条目不会被列为待删。
QVector<QString> duplicateCachePathsToRemove();

/// 删除条目自己的缓存（音乐删正文与 JSON，影视删整个文件夹）；
/// 不存在视为成功。Windows 上文件被播放器占用时会失败，调用方可延迟重试。
bool removeForItem(const MediaItem &item);
/// 标记/清除当前播放器正在读取的缓存正文，空路径表示没有。
/// @note 下载完成后的后台清理和播放并行发生时，不能删除正在播放的正文；
///       删除入口先查这个标记，命中时返回 false 让调用方保留重试标记。
void setActivePlaybackPath(const QString &cachePath);
bool isActivePlaybackPath(const QString &cachePath);
/// 按缓存正文路径精确删除该条缓存，不按条目身份重新扫描。
/// 只允许 media-cache 根目录下的路径；影视条目删空父目录，但不会碰
/// lyrics-cache 等其他旁车缓存。文件不存在视为成功。
bool removeCachePath(const QString &cachePath);
/// 判断路径是否是 media-cache 能管理的正文路径。
/// 缓存根本身、根外路径、空路径都返回 false；用于区分“永远删不掉”
/// 的失效标记与“暂时被占用”的重试。
bool isManagedCachePath(const QString &cachePath);

/// 只有可按字节 Range 读取的在线直链才适合整段落盘。
bool isCacheable(const MediaItem &item);
qint64 fileSize(const QString &cachePath);
bool readState(const QString &cachePath, State *state);
/// 写入旁车元数据；缓存数据本身由 StreamProxy 负责追加。
/// extension 为空时按 URL/Content-Type 推断；HLS 合并转封装后必须显式传 ".mp4"，
/// 否则 m3u8 地址会被推断成 ".m3u8" 或 ".ts"。
bool writeState(const QString &cachePath, const QString &identity, const QUrl &url,
                const QByteArray &contentType, qint64 totalBytes, bool complete,
                const QString &extension = QString(),
                const QString &cacheKey = QString());
/// 已完成缓存才算可离线播放：要求元数据里有总长，且文件大小正好等于总长。
/// 数据已完整但元数据来不及标 complete（例如刚写完就崩溃）也按完成处理。
/// @param preResolutionUrl 解析网页播放页之前的原始地址。网页解析会把条目
///        的主地址替换成真实 m3u8/MP4，而缓存是按解析前的条目身份写入的；
///        用原始地址再查一次，才能命中同一集已完成的缓存。
QString completeFileForItem(const MediaItem &item,
                            const QUrl &preResolutionUrl = QUrl());
/// 有部分数据但尚未完整时返回缓存路径；完整时返回空，让调用方优先用完整文件。
QString partialFileForItem(const MediaItem &item,
                           const QUrl &preResolutionUrl = QUrl());
/// 读取 HLS 影视播放缓存的视频轨续传现场，供手动下载复用已完成分片。
/// 没有续传状态、分片数量为 0 或缺少播放列表指纹时返回 false；缺少指纹
/// 无法保证新旧分片属于同一条时间线，宁可从头下载也不能拼接。
/// @param preResolutionUrl 网页播放页解析前的原始地址，用于兼容缓存身份。
bool hlsTrackSeedForItem(const MediaItem &item, HlsTrackSeed *seed,
                         const QUrl &preResolutionUrl = QUrl());

} // namespace MediaCache

#endif // MEDIACACHE_H
