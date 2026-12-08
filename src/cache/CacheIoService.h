#ifndef CACHEIOSERVICE_H
#define CACHEIOSERVICE_H

#include "media/MediaItem.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

class QThread;

/// 缓存目录的后台 I/O 工作对象，始终运行在 CacheIoService 持有的线程里。
///
/// 只做三件重活：递归统计目录体积、递归统计整棵缓存树、按条目重试删除。
/// 这些操作在大影视条目（上千分片）上会阻塞界面线程，必须挪出 UI 线程；
/// 另外任何缓存结构变化仍然留在调用方线程，避免两处同时改同一个目录。
class CacheIoWorker : public QObject
{
    Q_OBJECT

public:
    explicit CacheIoWorker(QObject *parent = nullptr);

    void scanDirectorySizes(const QStringList &directories);
    void scanTree(const QString &root);
    void removeItemWithRetry(const MediaItem &item, int attempts, int intervalMs);

signals:
    void directorySizesReady(const QHash<QString, qint64> &sizes);
    void treeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                        int partialMarkers, int resumeMarkers);
    void itemRemovalFinished(const QString &displayName, bool ok);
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
    /// 后台按条目删除缓存，失败时按 intervalMs 间隔重试到 attempts 次。
    void removeItemWithRetry(const MediaItem &item, int attempts, int intervalMs);

public slots:
    /// 应用退出前停线程，未完成的统计/删除会被丢弃（缓存清理下次启动重来）。
    void shutdown();

signals:
    void directorySizesReady(const QHash<QString, qint64> &sizes);
    void treeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                        int partialMarkers, int resumeMarkers);
    void itemRemovalFinished(const QString &displayName, bool ok);

private:
    explicit CacheIoService(QObject *parent = nullptr);
    ~CacheIoService() override;

    QThread *m_thread = nullptr;
    CacheIoWorker *m_worker = nullptr;
};

#endif // CACHEIOSERVICE_H
