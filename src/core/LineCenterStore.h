#ifndef LINECENTERSTORE_H
#define LINECENTERSTORE_H

#include "media/MediaItem.h"

#include <QString>
#include <QUrl>
#include <QVector>

/// 线路中心的轻量持久化：只记录“这条线路最近一次探测结果”和
/// 每个播放条目的手动锁定线路，不保存完整 URL（签名/令牌不应落盘）。
///
/// 线路身份按 scheme + host + port + path 计算，主动丢掉 query/fragment；
/// 同一 CDN 路径换签名仍视为同一条线路，避免每次搜索都生成新记录。
namespace LineCenterStore {

struct LineState
{
    /// 最近一次成功的首字节延迟；未知或失败为 -1。
    qint64 latencyMs = -1;
    qint64 lastSuccessAtMs = 0;
    qint64 lastFailureAtMs = 0;
    /// 最近一次失败原因；成功时清空。只保留短文本，避免把完整地址落盘。
    QString lastError;
};

/// 线路稳定身份：去掉 query/fragment/userInfo，保留 scheme/host/port/path。
/// 地址无效或为空时返回空字符串。
QString lineKey(const QUrl &url);

/// 条目当前可选的去重线路列表；顺序沿用 playbackCandidateUrls。
QVector<QUrl> candidateLines(const MediaItem &item);

/// 读取某条线路最近一次记录；没有记录返回默认值。
LineState stateFor(const QUrl &url);

/// 记录一次探测或真实播放结果。
/// @param latencyMs 成功时传首字节耗时；失败传 -1。
/// @param error 失败原因；成功传空字符串。
/// @return 结果写入成功返回 true；数据目录不可写或 key 无效返回 false。
bool recordProbe(const QUrl &url, bool success, qint64 latencyMs,
                 const QString &error = QString());

/// 查询条目手动锁定的线路 key；没有锁定返回空字符串。
QString lockedLineKeyForItem(const MediaItem &item);

/// 设置/清除条目手动锁定线路。key 为空时清除。
/// @return 写入成功返回 true。
bool setLockedLineKeyForItem(const MediaItem &item, const QString &key);

} // namespace LineCenterStore

#endif // LINECENTERSTORE_H
