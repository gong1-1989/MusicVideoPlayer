#ifndef CACHETYPES_H
#define CACHETYPES_H

#include "media/MediaItem.h"

#include <QString>
#include <QUrl>

/// 缓存层的纯数据快照：只有字段，没有任何磁盘行为。
///
/// 把它单独放在一个头里，是为了让界面层可以只依赖"数据形状"而不依赖
/// 缓存实现（目录布局、旁车 JSON、锁与重试）。此前界面头文件直接包含
/// `cache/MediaCache.h`，任何缓存实现改动都会连带重编整个界面层。
struct CacheState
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
struct CacheHlsTrackSeed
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
struct CacheEntry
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

/// 缓存目录整棵树的统计结果，供诊断包导出与界面汇总使用。
/// @note 统计一次遍历完成，语义与旧版 DiagnosticsDialog 内联实现一致：
///       根目录下所有文件（含隐藏）计入 files/totalBytes；按文件名后缀区分
///       完成标记、未完成标记与续传标记。
struct CacheTreeStats
{
    qint64 totalBytes = 0;
    int files = 0;
    int completeMarkers = 0;
    int partialMarkers = 0;
    int resumeMarkers = 0;
};

#endif // CACHETYPES_H
