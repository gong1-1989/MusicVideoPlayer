#ifndef DOWNLOADCONTROLLER_H
#define DOWNLOADCONTROLLER_H

#include "media/MediaItem.h"
#include "cache/MediaCache.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <functional>

class DownloadManager;
class DownloadManagerDialog;
class HlsCacheCoordinator;
class HttpClient;
class LyricsDownloader;
class QWidget;

/// 下载入口：按设置里的默认目录直接生成不冲突的文件名，不再弹路径选择。
/// 队列、续传、退出保留由 DownloadManager 负责；本类只做界面装配和提示。
class DownloadController : public QObject
{
    Q_OBJECT

public:
    DownloadController(HttpClient *http, QWidget *dialogParent, QObject *parent = nullptr,
                       HlsCacheCoordinator *hlsCoordinator = nullptr);
    /// 先销毁下载管理器再让其子对象析构：DownloadManager 析构会调用协调器
    /// 撤销请求，协调器若先作为 QObject 子对象被删除就会留下悬空指针。
    ~DownloadController() override;

    /// 播放侧和下载侧必须共用同一个缓存协调器，进程内才只有一个活动
    /// HlsCacheBuilder。主窗口直接取本控制器创建/注入的实例。
    HlsCacheCoordinator *hlsCacheCoordinator() const { return m_hlsCoordinator; }

    /// 下载前按 sourceId 从源配置补回内存态 Cookie；不改变落盘内容。
    void setMediaItemResolver(std::function<MediaItem(const MediaItem &)> resolver);

    /// 当前正在播放的同一条目如果换过备用线路，下载应跟随实际线路，
    /// 不能重新去请求已经失败的主线路。返回空表示没有可用覆盖地址。
    void setActiveSourceResolver(std::function<QUrl(const MediaItem &)> resolver);

    /// 把手动 HLS 下载的分片请求接到播放器流转代理，和播放/整段缓存共用缓存。
    void setHlsProxyUrlResolver(
        std::function<QUrl(const QUrl &, const QHash<QString, QString> &,
                           const QString &, const QString &, const QUrl &)> resolver);

    /// @param preResolutionUrl 网页播放页解析前的原始地址；用于命中按原始
    ///        条目身份写入的播放缓存，避免缓存已完成却重新走网络。
    void download(const MediaItem &item,
                  const QUrl &preResolutionUrl = QUrl());
    /// 整组下载合集条目：保存到“影视/合集名”或“音乐/合集名”子目录，
    /// collectionFolder 为空时按条目的 collectionTitle/title 推导。
    void downloadInCollection(const MediaItem &item,
                              const QString &collectionFolder = QString(),
                              const QUrl &preResolutionUrl = QUrl());
    void openManager();
    /// 把缓存中心选中的完整播放缓存转成用户下载目录里的成品文件。
    /// @param error 失败原因，可为空。
    /// @return 已入队/复制成功返回 true；未完成、播放中或缓存不可用时返回 false。
    bool exportCacheEntry(const MediaCache::Entry &entry, QString *error = nullptr);
    /// 读取设置并应用同时下载路数；智能推荐会按当前 CPU/网络重新计算。
    void applyDownloadConcurrency();
    /// 读取设置里的全局限速并立即应用到运行中的下载队列。
    void applyDownloadSpeedLimit();

    bool hasActiveDownloads() const;
    int activeDownloadCount() const;
    /// 当前队列里是否有同一影视条目正在下载。主窗口据此暂停后台整段缓存，
    /// 避免播放缓存和手动下载同时回源同一集、互相抢带宽。
    bool hasActiveDownloadFor(const MediaItem &item) const;
    /// 同一影视条目是否已经成功下载。手动下载完成后后台整段缓存不再需要
    /// 继续补，主窗口据此丢弃“下载结束再恢复缓存”的现场。
    bool hasCompletedDownloadFor(const MediaItem &item) const;
    void prepareForExit();

signals:
    void statusMessage(const QString &message);
    void itemDownloaded(const MediaItem &item, const QString &localPath);
    /// 队列状态变化（启动、暂停、完成、失败、移除）。只暴露变化，不把
    /// DownloadManager 本身泄漏给界面层。
    void downloadQueueChanged();

private:
    /// 下载公共实现；collectionFolder 为空时使用媒体类型根目录，
    /// 非空时在媒体类型目录下再建同名合集子目录。
    void downloadToDirectory(const MediaItem &item, const QString &collectionFolder,
                             const QUrl &preResolutionUrl);
    QWidget *lyricsMessageParent() const;
    void saveLyrics(const MediaItem &item, const QString &targetPath, const QString &text);
    void reportLyricsFailure(const MediaItem &item, const QString &message);

    HttpClient *m_http;
    QWidget *m_dialogParent;
    HlsCacheCoordinator *m_hlsCoordinator = nullptr;
    DownloadManager *m_manager = nullptr;
    LyricsDownloader *m_lyricsDownloader = nullptr;
    QPointer<DownloadManagerDialog> m_dialog;
    std::function<MediaItem(const MediaItem &)> m_itemResolver;
    std::function<QUrl(const MediaItem &)> m_activeSourceResolver;
    QString m_lastStatus;
};

#endif // DOWNLOADCONTROLLER_H
