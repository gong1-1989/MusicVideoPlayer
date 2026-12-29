#ifndef HLSCACHECOORDINATOR_H
#define HLSCACHECOORDINATOR_H

#include "media/MediaItem.h"

#include <QObject>
#include <QHash>
#include <QString>
#include <QUrl>
#include <QVector>

#include <functional>
#include <optional>

class DownloadRateLimiter;
class HlsCacheBuilder;
class HttpClient;

/// HLS 影视缓存的单实例协调器。
///
/// 播放侧整段缓存和下载侧两轨缓存都必须经过这里，进程内任何时刻只允许一个
/// HlsCacheBuilder 持有网络任务。播放请求优先：用户开始播放新条目时，正在
/// 跑的下载缓存会先保存续传点再让路；下载请求在播放缓存结束前排队，不会
/// 再出现两个构建器同时拉播放列表、分片和转封装。
///
/// 播放器本身不直接读取上游：它只读本机流转代理，代理命中 media-cache 中
/// 已写好的分片时直接返回本地字节，未命中时由唯一的缓存链路补齐。这样
/// “本地文件 > 本地缓存 > 边缓存边播放”与“禁止播放器直连拉取”由同一套
/// 状态机保证。
class HlsCacheCoordinator : public QObject
{
    Q_OBJECT

public:
    using UrlResolver = std::function<QUrl()>;
    using ProxyUrlResolver = std::function<QUrl(
        const QUrl &url, const QHash<QString, QString> &headers,
        const QString &cachePath, const QString &cacheIdentity,
        const QUrl &sourceOrigin)>;

    /// 下载缓存任务的可调参数；播放任务由协调器固定为完整正文。
    struct Options
    {
        bool tracksOnly = false;
        bool preferHighestVariant = false;
        bool retainCompletedTrackFiles = false;
        qint64 maxBytes = 0;
        DownloadRateLimiter *rateLimiter = nullptr;
    };

    explicit HlsCacheCoordinator(HttpClient *http, QObject *parent = nullptr);
    ~HlsCacheCoordinator() override;

    /// 播放侧让缓存器跟随播放器最近实际打开的码率。
    void setPlaybackTrackResolvers(UrlResolver video, UrlResolver audio);
    /// 让唯一的构建器把分片请求接到同一条流转代理，和播放共享分片缓存。
    void setProxyUrlResolver(ProxyUrlResolver resolver);

    /// 播放侧请求固定使用的 ID；界面按它过滤进度/完成/失败信号。
    static QString playbackRequestId();

    /// 请求当前播放条目的完整播放缓存。已有完整正文时返回 false，不再启动
    /// 构建器；播放器仍可直接播放本地文件。
    bool requestPlayback(const MediaItem &item, const QUrl &sourceUrl);

    /// 提交一个下载缓存请求；同 ID 的旧请求会被替换。请求可能排队，实际
    /// 启动、失败或完成都通过带 requestId 的信号回传。
    bool requestDownload(const QString &requestId, const MediaItem &item,
                         const QUrl &sourceUrl, const Options &options);

    /// 取消指定请求；活动任务走 stopForExit，保留分片续传点，不删除用户
    /// 已下载的内容。
    void cancelRequest(const QString &requestId);
    void cancelPlayback();

    /// 退出时停止活动构建器并丢弃全部排队请求，不再启动下一个。
    void shutdown();

    bool isActive(const QString &requestId) const;

signals:
    void requestStarted(const QString &requestId, const MediaItem &item);
    /// 活动请求被调用方撤销；下载列表和播放状态行据此清掉旧进度，
    /// 不能等 completed/failed，因为取消本身不会产生终态。
    void requestCancelled(const QString &requestId, const MediaItem &item);
    void progressChanged(const QString &requestId, const MediaItem &item,
                         int percent, const QString &detail,
                         qint64 received, qint64 total);
    void completed(const QString &requestId, const MediaItem &item,
                   const QString &cachePath);
    /// TracksOnly 请求的终态：两轨已完整写入 media-cache，调用方自行合成。
    /// subtitlePath 可空；language/name 仅用于 MP4 字幕轨元数据。
    void tracksReady(const QString &requestId, const MediaItem &item,
                     const QString &videoPath, const QString &audioPath,
                     bool hasAudio, const QString &subtitlePath,
                     const QString &subtitleLanguage, const QString &subtitleName);
    void failed(const QString &requestId, const MediaItem &item,
                const QString &message);
    void snapshotUnsupported(const QString &requestId, const MediaItem &item,
                             const QString &message);
    /// 构建器无法启动（非 HLS、缓存身份写入失败等）；下载侧据此回退旧链路。
    void requestRejected(const QString &requestId, const MediaItem &item,
                         const QString &message);

private:
    struct Request
    {
        QString id;
        MediaItem item;
        QUrl sourceUrl;
        Options options;
        bool playback = false;
        quint64 serial = 0;
    };

    void scheduleStart();
    void startNext();
    bool startRequest(const Request &request);
    void attachBuilder(const Request &request);
    void detachBuilder();
    void finishActive();
    void rejectActive(const QString &message);
    void preemptActiveForPlayback();
    void removePending(const QString &requestId);
    /// 把“构建器正在写的缓存目录”登记给 MediaCache：播放与下载任务启动时都
    /// 要登记，结束/取消/拒绝时传空清除。HLS 播放阶段没有正文文件、下载任务
    /// 完全没有播放器，播放侧的 activePlaybackPath 覆盖不到这里，删除入口
    /// 需要这份独立登记。
    void markActiveBuildPath(const QString &buildPath);

    HlsCacheBuilder *m_builder = nullptr;
    std::optional<Request> m_active;
    QVector<Request> m_pending;
    quint64 m_nextSerial = 0;
    bool m_startScheduled = false;
    bool m_shuttingDown = false;
    /// 已登记的构建中缓存目录，用于在任务切换时只清除自己登记的那一份。
    QString m_registeredBuildPath;
};

#endif // HLSCACHECOORDINATOR_H
