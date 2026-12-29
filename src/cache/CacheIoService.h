#ifndef CACHEIOSERVICE_H
#define CACHEIOSERVICE_H

#include "media/MediaItem.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>

class QThread;

/// 缓存目录的后台 I/O 工作对象，始终运行在 CacheIoService 持有的线程里。
///
/// 只做三类重活：递归统计目录体积、递归统计整棵缓存树、按条目/路径重试删除。
/// 这些操作在大影视条目（上千分片）上会阻塞界面线程，必须挪出 UI 线程；
/// 另外任何缓存结构变化仍然留在调用方线程，避免两处同时改同一个目录。
class CacheIoWorker : public QObject
{
    Q_OBJECT

public:
    explicit CacheIoWorker(QObject *parent = nullptr);

    void scanDirectorySizes(const QStringList &directories);
    void scanTree(const QString &root);
    /// 删除一个条目挂着的缓存：显式正文路径 + 条目身份 + 可选歌词缓存。
    /// 三者任一失败都按 intervalMs 间隔重试，直到 attempts 次或全部成功。
    /// @param managedPath 已确认在缓存根内的正文路径，空表示没有该标记。
    /// @param item 条目身份；无效表示只按路径删。
    /// @param withLyrics 是否同时删除该条目的歌词缓存。
    /// @param force 用户明确要求删除时为 true（忽略置顶标记）；自动清理传 false。
    void removeCaches(const QString &requestId, const QString &managedPath,
                      const MediaItem &item, bool withLyrics, int attempts,
                      int intervalMs, bool force = false);
    /// 删除一组缓存正文路径（缓存中心“合并重复副本”）。
    /// @param force 语义同 removeCaches：合并重复属于自动清理，必须传 false。
    void removePaths(const QString &requestId, const QStringList &paths,
                     int attempts, int intervalMs, bool force = false);
    /// 通知后台“进程要退出了”：正在重试的删除不再等下一次间隔，只把手上
    /// 这一轮做完就回报；由 CacheIoService::shutdown() 在停线程前调用。
    void beginDrain();

signals:
    void directorySizesReady(const QHash<QString, qint64> &sizes);
    void treeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                        int partialMarkers, int resumeMarkers);
    /// 一次删除请求的最终结果；requestId 由调用方给出，用于把结果对回自己的记录。
    void removalFinished(const QString &requestId, bool ok, const QString &detail);

private:
    /// 退出中标志：为真时所有重试链只做一轮就收尾，避免关窗时还等 5 秒重试。
    std::atomic<bool> m_draining{false};
};

/// 缓存后台 I/O 的进程级单例。
///
/// @note 只创建一条线程：缓存统计与删除都是短任务，串行执行即可，且串行能
///       天然避免两个删除任务同时操作同一目录。所有请求通过队列投递，
///       调用方（界面线程）只拿信号，不等待返回值。
class CacheIoService : public QObject
{
    Q_OBJECT

public:
    static CacheIoService *instance();

    /// 后台递归统计若干条目目录的体积，完成后发 directorySizesReady。
    void scanDirectorySizes(const QStringList &directories);
    /// 后台统计缓存根整棵树；导出诊断包时用它替代界面线程里的 QDirIterator。
    void scanTree(const QString &root);
    /// 后台删除一个条目挂着的缓存（显式路径 + 条目身份 + 可选歌词），
    /// 失败时按 intervalMs 间隔重试到 attempts 次，完成后发 removalFinished。
    void removeCaches(const QString &requestId, const QString &managedPath,
                      const MediaItem &item, bool withLyrics, int attempts,
                      int intervalMs, bool force = false);
    /// 后台删除一组缓存正文路径（缓存中心合并重复副本）。
    void removePaths(const QString &requestId, const QStringList &paths,
                     int attempts, int intervalMs, bool force = false);

public slots:
    /// 应用退出前停线程，未完成的统计/删除会被丢弃（缓存清理下次启动重来）。
    void shutdown();

signals:
    void directorySizesReady(const QHash<QString, qint64> &sizes);
    void treeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                        int partialMarkers, int resumeMarkers);
    void removalFinished(const QString &requestId, bool ok, const QString &detail);

private:
    explicit CacheIoService(QObject *parent = nullptr);
    ~CacheIoService() override;

    QThread *m_thread = nullptr;
    CacheIoWorker *m_worker = nullptr;
};

#endif // CACHEIOSERVICE_H
