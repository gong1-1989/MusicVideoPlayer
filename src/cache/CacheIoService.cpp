/// @file CacheIoService.cpp
/// @brief 缓存目录后台统计与重试删除的实现。
#include "cache/CacheIoService.h"

#include "cache/LyricsCache.h"
#include "cache/MediaCache.h"
#include "util/Logging.h"

#include <QCoreApplication>
#include <QDir>
#include <QLoggingCategory>
#include <QMetaObject>
#include <QThread>
#include <utility>

Q_LOGGING_CATEGORY(lcCacheIo, "mvp.cache.io")

CacheIoWorker::CacheIoWorker(QObject *parent)
    : QObject(parent)
{
}

/// @brief 逐个统计条目目录的递归体积。
/// @note 单个目录统计失败按 0 处理：目录可能刚被删除，调用方下一轮刷新会
///       自动剔除该条目，不需要在这里区分错误。
void CacheIoWorker::scanDirectorySizes(const QStringList &directories)
{
    QHash<QString, qint64> sizes;
    sizes.reserve(directories.size());
    for (const QString &dir : directories) {
        if (dir.isEmpty())
            continue;
        sizes.insert(dir, MediaCache::directoryBytes(dir));
    }
    emit directorySizesReady(sizes);
}

void CacheIoWorker::scanTree(const QString &root)
{
    const MediaCache::TreeStats stats = MediaCache::scanTree(root);
    emit treeStatsReady(stats.totalBytes, stats.files, stats.completeMarkers,
                        stats.partialMarkers, stats.resumeMarkers);
}

void CacheIoWorker::beginDrain()
{
    m_draining.store(true, std::memory_order_relaxed);
}

/// @brief 在后台线程删除条目挂着的缓存，Windows 文件占用时按间隔重试。
/// @note 重试间隔用 QThread::msleep 阻塞本工作线程，而不是界面定时器：
///       删除本来就要等播放器释放句柄，占用界面线程的定时器链会让整窗
///       在每次删集时抖动。三条清理互相独立，某一条已经成功就不再重复删。
///       进程退出时 beginDrain() 会把重试链收成一轮，保证关窗不被间隔拖住。
void CacheIoWorker::removeCaches(const QString &requestId, const QString &managedPath,
                                 const MediaItem &item, bool withLyrics,
                                 int attempts, int intervalMs, bool force)
{
    const bool draining = m_draining.load(std::memory_order_relaxed);
    const int total = draining ? 1 : qMax(1, attempts);
    bool pathOk = managedPath.isEmpty();
    bool mediaOk = !item.isValid();
    // 自动清理命中“保留”条目时，MediaCache 会保留正文并返回成功；此时
    // 不能再把同一条目的歌词缓存删掉，否则用户保留的条目下次播放还要重新抓词。
    const bool keptByPin = !force
                           && ((!managedPath.isEmpty() && MediaCache::isPinned(managedPath))
                               || (item.isValid()
                                   && MediaCache::isPinned(
                                       MediaCache::filePathForItem(item))));
    if (keptByPin && pathOk && mediaOk) {
        MVP_LOG_INFO(lcCacheIo) << "条目已标记保留，跳过自动清理（含歌词缓存）"
                                << item.displayName();
        emit removalFinished(requestId, true, QString());
        return;
    }
    bool lyricsOk = !(withLyrics && item.isValid()) || keptByPin;

    for (int attempt = 0; attempt < total; ++attempt) {
        if (attempt > 0 && intervalMs > 0)
            QThread::msleep(static_cast<unsigned long>(intervalMs));
        if (!pathOk)
            pathOk = MediaCache::removeCachePath(managedPath, force);
        if (!mediaOk)
            mediaOk = MediaCache::removeForItem(item, force);
        if (!lyricsOk)
            lyricsOk = LyricsCache::removeForItem(item);
        if (pathOk && mediaOk && lyricsOk)
            break;
        // 退出流程里连着删多个临时条目：一轮删不掉的（句柄还在）不再等间隔，
        // 直接报失败，剩下的交给下次启动后的清理机会。
        if (m_draining.load(std::memory_order_relaxed))
            break;
    }

    QStringList failed;
    if (!pathOk)
        failed.append(QStringLiteral("正文路径"));
    if (!mediaOk)
        failed.append(QStringLiteral("播放缓存"));
    if (!lyricsOk)
        failed.append(QStringLiteral("歌词缓存"));
    if (!failed.isEmpty()) {
        MVP_LOG_WARNING(lcCacheIo) << "条目缓存多次重试仍未删除" << item.displayName()
                                   << failed.join(QStringLiteral("、"));
    }
    emit removalFinished(requestId, failed.isEmpty(),
                         failed.isEmpty() ? QString()
                                          : failed.join(QStringLiteral("、")) + QStringLiteral("未删除"));
}

/// @brief 在后台线程删除一组缓存正文路径（合并重复副本）。
/// @note 每条路径只删一次成功的就不再重试；仍有剩余时整体再等一个间隔重试。
void CacheIoWorker::removePaths(const QString &requestId, const QStringList &paths,
                                int attempts, int intervalMs, bool force)
{
    QStringList pending = paths;
    const int total = m_draining.load(std::memory_order_relaxed) ? 1 : qMax(1, attempts);
    for (int attempt = 0; attempt < total && !pending.isEmpty(); ++attempt) {
        if (attempt > 0 && intervalMs > 0)
            QThread::msleep(static_cast<unsigned long>(intervalMs));
        QStringList still;
        for (const QString &path : std::as_const(pending)) {
            if (!MediaCache::removeCachePath(path, force))
                still.append(path);
        }
        pending = still;
        if (m_draining.load(std::memory_order_relaxed))
            break;
    }
    if (!pending.isEmpty()) {
        MVP_LOG_WARNING(lcCacheIo) << "缓存副本多次重试仍未删除" << pending.size() << "个";
    }
    emit removalFinished(requestId, pending.isEmpty(),
                         pending.isEmpty()
                             ? QString()
                             : QStringLiteral("%1 个副本未删除").arg(pending.size()));
}

CacheIoService::CacheIoService(QObject *parent)
    : QObject(parent)
{
    // 跨线程信号要用到的容器类型必须先注册，否则 QueuedConnection 会丢弃事件。
    qRegisterMetaType<QHash<QString, qint64>>("QHash<QString,qint64>");
    qRegisterMetaType<QStringList>("QStringList");
    qRegisterMetaType<MediaItem>("MediaItem");

    m_thread = new QThread;
    m_thread->setObjectName(QStringLiteral("mvp-cache-io"));
    m_worker = new CacheIoWorker;
    m_worker->moveToThread(m_thread);

    connect(m_worker, &CacheIoWorker::directorySizesReady,
            this, &CacheIoService::directorySizesReady);
    connect(m_worker, &CacheIoWorker::treeStatsReady, this,
            &CacheIoService::treeStatsReady);
    connect(m_worker, &CacheIoWorker::removalFinished, this,
            &CacheIoService::removalFinished);

    m_thread->start();
}

CacheIoService::~CacheIoService()
{
    shutdown();
}

/// @brief 进程内单例；首次使用时创建并挂到 aboutToQuit 上优雅停线程。
/// @note 故意不回收：后台线程与工作对象随进程退出一起释放，避免静态析构
///       阶段再去操作已经停止的事件循环。
CacheIoService *CacheIoService::instance()
{
    static CacheIoService *service = nullptr;
    if (service == nullptr) {
        service = new CacheIoService;
        if (QCoreApplication::instance() != nullptr) {
            QObject::connect(QCoreApplication::instance(),
                             &QCoreApplication::aboutToQuit, service,
                             &CacheIoService::shutdown);
        }
    }
    return service;
}

void CacheIoService::scanDirectorySizes(const QStringList &directories)
{
    if (directories.isEmpty() || m_worker == nullptr)
        return;
    // 用上下文对象投递：lambda 在工作线程执行，参数随 lambda 复制过去，
    // 不需要额外的槽声明。
    CacheIoWorker *worker = m_worker;
    QMetaObject::invokeMethod(m_worker,
                              [worker, directories] {
                                  worker->scanDirectorySizes(directories);
                              },
                              Qt::QueuedConnection);
}

void CacheIoService::scanTree(const QString &root)
{
    if (root.isEmpty() || m_worker == nullptr)
        return;
    CacheIoWorker *worker = m_worker;
    QMetaObject::invokeMethod(m_worker, [worker, root] { worker->scanTree(root); },
                              Qt::QueuedConnection);
}

void CacheIoService::removeCaches(const QString &requestId, const QString &managedPath,
                                  const MediaItem &item, bool withLyrics, int attempts,
                                  int intervalMs, bool force)
{
    if (m_worker == nullptr)
        return;
    CacheIoWorker *worker = m_worker;
    QMetaObject::invokeMethod(m_worker,
                              [worker, requestId, managedPath, item, withLyrics, attempts,
                               intervalMs, force] {
                                  worker->removeCaches(requestId, managedPath, item,
                                                       withLyrics, attempts, intervalMs,
                                                       force);
                              },
                              Qt::QueuedConnection);
}

void CacheIoService::removePaths(const QString &requestId, const QStringList &paths,
                                 int attempts, int intervalMs, bool force)
{
    if (m_worker == nullptr || paths.isEmpty())
        return;
    CacheIoWorker *worker = m_worker;
    QMetaObject::invokeMethod(m_worker,
                              [worker, requestId, paths, attempts, intervalMs, force] {
                                  worker->removePaths(requestId, paths, attempts, intervalMs,
                                                      force);
                              },
                              Qt::QueuedConnection);
}

/// @brief 停线程前把已投递的统计/删除跑完，最多等 5 秒。
/// @note 顺序很重要：先置退出中标志（正在重试的删除只做一轮），再把
///       "退出事件循环"作为队列末项投递。Qt 的排队调用是 FIFO，排在它前面的
///       删除会先执行完，然后线程才退出——这样退出前投递的删除不会像旧实现
///       那样被丢弃，用户也不会为了等重试间隔卡住关窗。
void CacheIoService::shutdown()
{
    if (m_thread == nullptr || !m_thread->isRunning())
        return;
    if (m_worker != nullptr)
        m_worker->beginDrain();
    QThread *thread = m_thread;
    QMetaObject::invokeMethod(m_worker, [thread] { thread->quit(); }, Qt::QueuedConnection);
    if (!thread->wait(5000)) {
        MVP_LOG_WARNING(lcCacheIo) << "缓存 I/O 线程未在 5 秒内退出，强制结束";
        thread->quit();
        thread->wait(1000);
    }
}
