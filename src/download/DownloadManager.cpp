/// @file DownloadManager.cpp
/// @brief 下载队列管理：任务持久化、并发调度、路径预留、缓存导入与失败恢复。
#include "download/DownloadManager.h"
#include "util/Logging.h"

#include "download/DownloadConcurrency.h"

#include "cache/MediaCache.h"
#include "cache/LyricsCache.h"
#include "cache/HlsCacheCoordinator.h"
#include "download/DownloadPaths.h"
#include "download/DownloadTask.h"
#include "download/MediaRemux.h"
#include "media/MediaItem.h"
#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "settings/AppSettings.h"
#include "storage/StoragePaths.h"
#include "util/HeaderPolicy.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcDownloadManager, "mvp.download.manager")

namespace {

const int kMaxCompletedJobs = 100;
/// 下载状态只是队列元数据，正常远小于播放列表；给手工编辑/异常膨胀设上限，
/// 避免启动时 readAll() 把几十 MB 内容整体读进内存。
constexpr qint64 kMaxStateFileBytes = 16LL * 1024 * 1024;
/// 批量点下载时不要把所有任务同时拉起来：HLS 单任务还可能再开多路 Range。
/// 默认 2 路由 setMaxConcurrentDownloads() 按用户设置覆盖，范围 1..10。

bool sameQueueIdentity(const MediaItem &a, const MediaItem &b)
{
    // mediaIdentity 为了跨源去重会丢掉在线直链的查询串；下载队列不能只看它，
    // 否则同一站点所有 `outer/url?id=...` 歌曲都会被当成同一条任务。
    return a.type == b.type && mediaIdentity(a) == mediaIdentity(b)
           && a.title == b.title && a.artist == b.artist && a.url == b.url;
}

/// @brief 从 `media.video.ts` / `media.audio.ts` 反推条目缓存正文 `media`。
/// @return 无法识别轨道文件名时返回空。
QString cacheBodyFromTrackPath(const QString &trackPath)
{
    if (trackPath.trimmed().isEmpty())
        return QString();
    const QFileInfo info(trackPath);
    const QString name = info.fileName();
    int marker = name.indexOf(QStringLiteral(".video"), 0, Qt::CaseInsensitive);
    if (marker <= 0)
        marker = name.indexOf(QStringLiteral(".audio"), 0, Qt::CaseInsensitive);
    if (marker <= 0)
        return QString();
    return info.absolutePath() + QLatin1Char('/') + name.left(marker);
}

/// @brief 下载任务的有效单文件上限；0 表示使用全局默认。
qint64 effectiveDownloadLimit(const DownloadJob &job)
{
    return job.maxBytes > 0 ? job.maxBytes : NetLimits::kDownloadBytes;
}

void backupCorruptState(const QString &statePath)
{
    const QString backup = statePath + QStringLiteral(".corrupt");
    QFile::remove(backup);
    if (!QFile::rename(statePath, backup))
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件损坏，且无法备份到" << backup;
    else
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件损坏，已备份到" << backup;
}

} // namespace

DownloadManager::DownloadManager(HttpClient *http, QObject *parent,
                                 HlsCacheCoordinator *hlsCoordinator)
    : QObject(parent)
    , m_http(http)
    , m_hlsCoordinator(hlsCoordinator)
    , m_statePath(StoragePaths::dataFile(QStringLiteral("downloads.json")))
{
    // 未由界面注入协调器时（测试或独立下载管理器）自建一个；桌面端必须
    // 注入 MainWindow 使用的同一个实例，否则播放缓存和下载缓存仍会各跑一个
    // 构建器。协调器只允许一个活动请求，排队和抢占都在它内部完成。
    if (m_hlsCoordinator == nullptr) {
        m_ownedHlsCoordinator = new HlsCacheCoordinator(http, this);
        m_hlsCoordinator = m_ownedHlsCoordinator;
    }
    connect(m_hlsCoordinator, &HlsCacheCoordinator::requestStarted, this,
            [this](const QString &requestId, const MediaItem &) {
                if (!m_hlsRequests.contains(requestId))
                    return;
                const int index = indexOf(requestId);
                if (index < 0)
                    return;
                DownloadJob &job = m_jobs[index];
                // 协调器只有一个 HLS 缓存活动槽位；队列里的任务此前显示
                // “正在下载”会让人误以为十个任务在并发，实际只有一个在跑。
                job.status = DownloadJob::Status::Downloading;
                job.message = tr("正在下载影视轨");
                scheduleNotify();
            });
    connect(m_hlsCoordinator, &HlsCacheCoordinator::progressChanged, this,
            [this](const QString &requestId, const MediaItem &, int percent,
                   const QString &detail, qint64 received, qint64 total) {
                if (!m_hlsRequests.contains(requestId))
                    return;
                const int index = indexOf(requestId);
                if (index < 0)
                    return;
                DownloadJob &job = m_jobs[index];
                job.cachePercent = percent;
                // 缓存链路不经过 DownloadTask，字节数必须由这里回填；
                // 否则界面只能看到百分比在涨，速度永远是 0 B/s。
                // 100% 后已进入转封装，不再按末次文件大小制造速度尖峰。
                if (percent < 100) {
                    job.bytesReceived = qMax<qint64>(0, received);
                    job.bytesTotal = total > 0 ? total : -1;
                } else {
                    job.bytesReceived = 0;
                    job.bytesTotal = -1;
                }
                // 统一状态以“正在下载”开头；缓存链路只额外说明当前轨道，
                // 不再把内部链路名“影视缓存”暴露给下载列表。轨道都到 100%
                // 时立刻切到合成阶段，避免闪现“影视缓存完成”这类中间词。
                if (percent >= 100)
                    job.message = tr("正在合成 MP4");
                else if (detail.isEmpty())
                    job.message = tr("正在下载影视轨");
                else
                    job.message = tr("正在下载：%1").arg(detail);
                scheduleNotify();
            });
    // 下载请求固定 tracksOnly=true，终态只会是 tracksReady/failed；不再
    // 监听 completed，避免把 media-cache 生成的整段正文复制进下载目录（
    // 那正是上一版被否决的重复存储路径）。
    connect(m_hlsCoordinator, &HlsCacheCoordinator::tracksReady, this,
            [this](const QString &requestId, const MediaItem &, const QString &videoPath,
                   const QString &audioPath, bool hasAudio,
                   const QString &subtitlePath, const QString &subtitleLanguage,
                   const QString &subtitleName) {
                MVP_LOG_INFO(lcDownloadManager) << "下载收到两轨就绪：" << requestId
                                                << videoPath << audioPath << hasAudio
                                                << subtitlePath;
                if (!m_hlsRequests.remove(requestId))
                    return;
                const int index = indexOf(requestId);
                if (index < 0)
                    return;
                DownloadJob &job = m_jobs[index];
                job.cacheVideoPath = videoPath;
                job.cacheAudioPath = audioPath;
                job.cacheHasAudio = hasAudio;
                job.cacheSubtitlePath = subtitlePath;
                job.cacheSubtitleLanguage = subtitleLanguage;
                job.cacheSubtitleName = subtitleName;
                scheduleSave();
                // FFmpeg 可能在缓存期间被清理/拦截；此时不能把任务直接判失败，
                // 退回旧 TS 链路，至少能交付完整视频。
                if (!MediaRemux::isAvailable()) {
                    fallbackCacheBackedToLegacy(requestId,
                                                tr("没有找到 FFmpeg，改用分片下载"));
                    return;
                }
                if (!startCacheCompose(requestId, videoPath, audioPath, hasAudio,
                                       subtitlePath, subtitleLanguage, subtitleName)) {
                    MVP_LOG_WARNING(lcDownloadManager) << "两轨就绪后无法启动合成：" << requestId;
                    job.cachePercent = 0;
                    finishJob(requestId, job.filePath, false,
                              tr("播放缓存已完成，但无法合成 MP4"));
                }
            });
    connect(m_hlsCoordinator, &HlsCacheCoordinator::failed, this,
            [this](const QString &requestId, const MediaItem &, const QString &message) {
                if (!m_hlsRequests.remove(requestId))
                    return;
                const int index = indexOf(requestId);
                if (index < 0)
                    return;
                finishJob(requestId, m_jobs.at(index).filePath, false,
                          message.isEmpty() ? tr("播放缓存下载失败") : message);
            });
    connect(m_hlsCoordinator, &HlsCacheCoordinator::snapshotUnsupported, this,
            [this](const QString &requestId, const MediaItem &, const QString &) {
                if (!m_hlsRequests.contains(requestId))
                    return;
                const int index = indexOf(requestId);
                if (index < 0)
                    return;
                // 等 failed 信号收尾后，界面仍能看到“强制下载当前分片”入口；
                // 用户确认后 retryJob 会切回旧 DownloadTask 快照链路。
                m_jobs[index].needsSnapshotConsent = true;
            });
    connect(m_hlsCoordinator, &HlsCacheCoordinator::requestRejected, this,
            [this](const QString &requestId, const MediaItem &, const QString &message) {
                if (!m_hlsRequests.remove(requestId))
                    return;
                fallbackCacheBackedToLegacy(
                    requestId, message.isEmpty() ? tr("播放缓存不可用，改用分片下载")
                                                 : message);
            });

    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(900);
    connect(m_saveTimer, &QTimer::timeout, this, &DownloadManager::saveNow);

    m_notifyTimer = new QTimer(this);
    m_notifyTimer->setSingleShot(true);
    m_notifyTimer->setInterval(280);
    connect(m_notifyTimer, &QTimer::timeout, this, [this] {
        emit jobsChanged();
    });

    m_speedTimer = new QTimer(this);
    m_speedTimer->setInterval(500);
    connect(m_speedTimer, &QTimer::timeout, this, &DownloadManager::sampleTransferSpeeds);
    m_speedTimer->start();

    m_chunkCopyTimer = new QTimer(this);
    // 三类复制都按固定块搬运，主线程不会因为大文件整段复制而卡住。
    m_chunkCopyTimer->setInterval(0);
    connect(m_chunkCopyTimer, &QTimer::timeout, this, &DownloadManager::copyChunks);

    m_cacheCleanupTimer = new QTimer(this);
    m_cacheCleanupTimer->setInterval(10000);
    connect(m_cacheCleanupTimer, &QTimer::timeout,
            this, &DownloadManager::cleanupPendingCaches);

    m_rateLimiter.setBytesPerSecond(
        qint64(AppSettings::downloadSpeedLimitKBps()) * 1024);

    load();
    // 旧版本的暂存分片落在下载目录里；先清掉遗留目录，
    // 让下载目录只剩用户可见的成品文件。
    QTimer::singleShot(0, this, &DownloadManager::cleanLegacyDownloadCaches);
    // 上次退出时播放器仍占用缓存，删除会失败；这次启动先补清理。
    QTimer::singleShot(0, this, &DownloadManager::cleanupPendingCaches);
    QTimer::singleShot(0, this, &DownloadManager::resumePending);
}

DownloadManager::~DownloadManager()
{
    // 先置退出标记，避免 stopForExit 同步发出的 finished 回调继续排队/保存。
    m_shuttingDown = true;
    // 不能边遍历 m_tasks 边让 finished 回调 remove 同一容器；先整体摘出。
    const QHash<QString, QPointer<DownloadTask>> tasks = m_tasks;
    m_tasks.clear();
    for (const QPointer<DownloadTask> &task : tasks) {
        if (!task.isNull())
            task->stopForExit();
    }
    // cache-backed 下载的构建器由协调器统一持有；本类只撤销自己的请求，
    // 协调器会 stopForExit 保留轨道续传点。外部注入的协调器不能在这里
    // shutdown，MainWindow 还要继续用同一个实例服务播放缓存。
    const QSet<QString> hlsRequests = m_hlsRequests;
    m_hlsRequests.clear();
    for (const QString &requestId : hlsRequests) {
        if (m_hlsCoordinator != nullptr)
            m_hlsCoordinator->cancelRequest(requestId);
    }
    if (m_ownedHlsCoordinator != nullptr)
        m_ownedHlsCoordinator->shutdown();
    const QHash<QString, QPointer<MediaRemux>> cacheRemuxes = m_cacheRemuxes;
    m_cacheRemuxes.clear();
    for (const QPointer<MediaRemux> &remux : cacheRemuxes) {
        if (!remux.isNull()) {
            remux->cancel();
            remux->deleteLater();
        }
    }
    for (auto *remux : m_remuxes)
        remux->cancel();
    m_remuxes.clear();
    m_remuxOutputs.clear();
    const QStringList copyIds = m_chunkCopies.keys();
    for (const QString &id : copyIds) {
        const auto it = m_chunkCopies.constFind(id);
        if (it == m_chunkCopies.constEnd())
            continue;
        // 种子复制保留暂存半成品；完整缓存和跨盘发布都删掉临时副本。
        cancelChunkCopy(id, it->kind, it->kind != ChunkCopyKind::Seed);
    }
    if (m_chunkCopyTimer != nullptr)
        m_chunkCopyTimer->stop();
    if (m_cacheCleanupTimer != nullptr)
        m_cacheCleanupTimer->stop();
    // 最近完成/暂停的状态可能还在 900 ms 合并窗口里；析构时兜底落盘。
    saveNow();
}

QString DownloadManager::reserveFilePath(const QString &directory,
                                         const QString &fileName) const
{
    return reserveFilePath(directory, fileName, QString());
}

QString DownloadManager::reserveFilePath(const QString &directory,
                                         const QString &fileName,
                                         const QString &ignoreId) const
{
    if (fileName.isEmpty())
        return QString();
    return DownloadPaths::uniqueFilePath(
        directory, fileName,
        [this, &ignoreId](const QString &candidate) {
            return isPathReserved(candidate, ignoreId);
        });
}

/// @brief 判断路径是否已被未完成任务预留（可忽略指定任务）。
bool DownloadManager::isPathReserved(const QString &path, const QString &ignoreId) const
{
    if (path.isEmpty())
        return false;
    // 正在转码的输出路径还没有写进 job.filePath，也必须占位，
    // 否则另一个下载可能选中同名 .mp4，转码完成时发生冲突。
    for (auto it = m_remuxOutputs.cbegin(); it != m_remuxOutputs.cend(); ++it) {
        if (!ignoreId.isEmpty() && it.key() == ignoreId)
            continue;
        if (DownloadPaths::pathsReferToSameFile(path, it.value()))
            return true;
    }
    for (const DownloadJob &job : m_jobs) {
        if (!ignoreId.isEmpty() && job.id == ignoreId)
            continue;
        // 已结束记录不再占用目标名：用户删掉最终文件后重新下载，
        // 不应该因为旧历史里还有同名记录而被迫加 (1)。
        if (job.status == DownloadJob::Status::Completed
            || job.status == DownloadJob::Status::Failed) {
            continue;
        }
        if (DownloadPaths::pathsReferToSameFile(path, job.filePath)
            || DownloadPaths::pathsReferToSameFile(path, job.workPath())
            || DownloadPaths::pathsReferToSameFile(path, job.partialPath())) {
            return true;
        }
    }
    return false;
}

/// @brief 判断路径是否被任意任务（含已完成）占用。
bool DownloadManager::isPathOwnedByAnyJob(const QString &path) const
{
    if (path.isEmpty())
        return false;
    // 延迟删除专用：Completed/Failed 也算占用，否则旧任务的 25ms 定时器
    // 可能把新任务刚完成的最终文件删掉。
    for (const DownloadJob &job : m_jobs) {
        if (DownloadPaths::pathsReferToSameFile(path, job.filePath)
            || DownloadPaths::pathsReferToSameFile(path, job.workPath())
            || DownloadPaths::pathsReferToSameFile(path, job.partialPath())) {
            return true;
        }
    }
    for (const QString &output : m_remuxOutputs) {
        if (DownloadPaths::pathsReferToSameFile(path, output))
            return true;
    }
    return false;
}

/// @brief 新建下载任务并入队。
/// @param item 媒体条目。
/// @param url 下载地址。
/// @param headers 下载请求头；Cookie/Referer 等由调用方按源配置补齐。
/// @param filePath 最终文件路径；同名冲突由队列统一分配序号。
/// @param hls 是否按 HLS 分片链路处理。
/// @param maxBytes 单任务体积上限；0 表示使用 NetLimits::kDownloadBytes。
/// @param queuedPath 输出实际排队路径，可为空。
/// @param alreadyQueued 输出是否命中已有任务，可为空。
/// @param seed 可选的播放缓存前缀，用于从已完成分片继续。
/// @return 新任务 id；重复任务或路径冲突时返回空。
QString DownloadManager::enqueue(const MediaItem &item, const QUrl &url,
                                 const QHash<QString, QString> &headers,
                                 const QString &filePath, bool hls, qint64 maxBytes,
                                 QString *queuedPath, bool *alreadyQueued,
                                 const CacheSeed *seed,
                                 const QUrl &preResolutionUrl)
{
    if (alreadyQueued != nullptr)
        *alreadyQueued = false;
    for (const DownloadJob &existing : m_jobs) {
        if (existing.status != DownloadJob::Status::Completed
            && existing.status != DownloadJob::Status::Failed
            && sameQueueIdentity(existing.item, item)) {
            if (queuedPath != nullptr)
                *queuedPath = existing.filePath;
            if (alreadyQueued != nullptr)
                *alreadyQueued = true;
            emit statusMessage(tr("该条目已在下载队列中"));
            return existing.id;
        }
    }

    DownloadJob job;
    job.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    job.item = item;
    job.url = url;
    job.headers = headers;
    // 即使调用方绕过 DownloadController，也不能让两个活动任务共用一个
    // 最终文件或同名的 .mvpdownload。
    const QFileInfo targetInfo(filePath);
    job.filePath = reserveFilePath(targetInfo.absolutePath(), targetInfo.fileName());
    if (job.filePath.isEmpty()) {
        emit statusMessage(tr("无法为下载分配唯一文件名，请检查下载目录"));
        return QString();
    }
    job.hls = hls;
    // 影视 HLS 直接以播放缓存两轨为数据源：HlsCacheBuilder 只把视频/音轨
    // 写入 media-cache，下载管理器再从两轨直接合成最终 MP4。下载暂存区只
    // 保留最终 MP4 的发布中间态，不再保存整段合并 TS，也不复制缓存正文。
    // 旧任务和直播/快照任务仍走原有暂存链路。
    job.cacheBacked = hls && item.type == MediaType::Video;
    job.cacheAliasUrl = preResolutionUrl;
    job.cachePercent = job.cacheBacked ? 0 : -1;
    if (job.cacheBacked) {
        job.segmentIndex = 0;
        job.segmentCount = 0;
    }
    job.maxBytes = maxBytes;
    job.status = DownloadJob::Status::Paused;
    job.message = job.cacheBacked ? tr("等待下载（影视轨）") : tr("等待下载");
    job.createdAt = QDateTime::currentDateTime();

    // HLS 无论音乐还是影视，最终都以 MP4 入库：分片先后落在暂存区，
    // 完成后由 FFmpeg 无损转封装；没有 FFmpeg 时才回退发布 TS。
    if (hls && !job.filePath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
        const QFileInfo info(job.filePath);
        const QString reserved = reserveFilePath(
            info.absolutePath(), info.completeBaseName() + QStringLiteral(".mp4"));
        if (reserved.isEmpty()) {
            emit statusMessage(tr("无法为下载分配唯一文件名，请检查下载目录"));
            return QString();
        }
        job.filePath = reserved;
    }

    // 所有下载统一进暂存区：音乐/影视、直链/HLS 都不在下载目录里产生半成品，
    // 成功后才发布到 job.filePath。cache-backed HLS 要等播放缓存完成后才
    // 创建最终 MP4 的暂存路径，下载过程中不再预建整段 TS。
    if (!job.cacheBacked) {
        const QString stagingSuffix =
            hls ? QStringLiteral("ts") : QFileInfo(job.filePath).suffix();
        job.stagingPath = stagingPathForJob(job, stagingSuffix);
    }
    if (seed != nullptr && seed->bytes > 0 && !seed->sourcePath.isEmpty()) {
        job.seedSourcePath = seed->sourcePath;
        job.seedBytes = seed->bytes;
        job.seedSegmentIndex = seed->segmentIndex;
        job.seedFingerprint = seed->fingerprint;
        job.seedCacheBodyPath = seed->cacheBodyPath;
        job.message = tr("准备复用播放缓存已完成分片");
    }

    m_jobs.append(job);
    if (queuedPath != nullptr)
        *queuedPath = job.filePath;
    scheduleSave();
    scheduleNotify();
    pumpQueue();
    return job.id;
}

/// @brief 从完整播放缓存生成下载文件，避免重复网络下载。
/// @return 导入任务的 id；缓存不可用、超限或不归本条目时返回空。
QString DownloadManager::importFromCache(const MediaItem &item, const QString &cachePath,
                                         const QString &filePath, qint64 maxBytes,
                                         QString *queuedPath, bool *alreadyQueued,
                                         bool stageInDownloadCache)
{
    if (alreadyQueued != nullptr)
        *alreadyQueued = false;
    for (const DownloadJob &existing : m_jobs) {
        if (existing.status != DownloadJob::Status::Completed
            && existing.status != DownloadJob::Status::Failed
            && sameQueueIdentity(existing.item, item)) {
            if (queuedPath != nullptr)
                *queuedPath = existing.filePath;
            if (alreadyQueued != nullptr)
                *alreadyQueued = true;
            emit statusMessage(tr("该条目已在下载队列中"));
            return existing.id;
        }
    }
    if (cachePath.isEmpty() || !QFileInfo(cachePath).isFile()
        || QFileInfo(cachePath).size() <= 0) {
        return QString();
    }
    const qint64 sourceSize = QFileInfo(cachePath).size();
    const qint64 limit = maxBytes > 0 ? maxBytes : NetLimits::kDownloadBytes;
    if (sourceSize > limit) {
        emit statusMessage(tr("播放缓存超过单文件下载上限，改为网络下载"));
        return QString();
    }
    // 缓存复制不经过 pumpQueue，必须在入口自己检查并发，否则批量下载
    // 会同时打开任意数量的缓存文件和目标文件。
    if (activeCount() >= m_maxConcurrentDownloads) {
        emit statusMessage(tr("下载任务已满，请稍后再试"));
        return QString();
    }

    DownloadJob job;
    job.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    job.item = item;
    job.url = preferredPlaybackUrl(item);
    job.headers = item.headers;
    const bool hlsJob = DownloadTask::looksLikeHls(preferredPlaybackUrl(item));
    QString targetPath = filePath;
    if (hlsJob
        && !targetPath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
        // HLS 完整播放缓存正文本身就是 MP4；不能因为源地址是 m3u8 就把
        // MP4 字节复制成 .ts 扩展名。音乐 HLS 同样按 MP4 入库。
        const QFileInfo info(targetPath);
        targetPath = info.absolutePath() + QLatin1Char('/') + info.completeBaseName()
                     + QStringLiteral(".mp4");
    }
    const QFileInfo targetInfo(targetPath);
    job.filePath = reserveFilePath(targetInfo.absolutePath(), targetInfo.fileName());
    if (job.filePath.isEmpty()) {
        emit statusMessage(tr("无法为下载分配唯一文件名，请检查下载目录"));
        return QString();
    }
    // 默认先落到应用暂存区，再统一发布到下载目录；下载目录里不会出现任务
    // 中间态。完整 HLS 影视缓存走直接发布时，避开 download-cache 里的整段
    // 正文副本，只在本任务最终目录写 `.mvpdownload`。
    if (stageInDownloadCache) {
        const QString stagingSuffix =
            hlsJob ? QStringLiteral("mp4") : QFileInfo(job.filePath).suffix();
        job.stagingPath = stagingPathForJob(job, stagingSuffix);
    }
    job.cacheCopySourcePath = cachePath;
    job.bytesTotal = sourceSize;
    job.bytesReceived = 0;
    job.maxBytes = limit;
    job.status = DownloadJob::Status::Downloading;
    job.message = tr("正在从播放缓存生成下载文件");
    job.createdAt = QDateTime::currentDateTime();

    m_jobs.append(job);
    if (!startCacheCopy(job.id, cachePath)) {
        const int index = indexOf(job.id);
        if (index >= 0) {
            const QString targetPath = m_jobs.at(index).filePath;
            finishJob(job.id, targetPath, false, tr("无法从播放缓存生成下载文件"));
        }
        return QString();
    }
    if (queuedPath != nullptr)
        *queuedPath = job.filePath;
    scheduleSave();
    scheduleNotify();
    return job.id;
}

/// @brief 返回当前在途（排队/下载/转码）任务数。
int DownloadManager::activeCount() const
{
    int count = 0;
    for (const DownloadJob &job : m_jobs) {
        if (job.status == DownloadJob::Status::Downloading)
            ++count;
    }
    return count;
}

/// @brief 注入播放代理分片解析器；只在播放代理可用时由主窗口设置。
void DownloadManager::setHlsProxyUrlResolver(HlsProxyUrlResolver resolver)
{
    m_hlsProxyUrlResolver = resolver;
    // 新链路的唯一构建器由协调器持有；这里同步注入，下载测试或独立管理器
    // 没有 MainWindow 时也能让分片走流转代理，而不是退化成直连。
    if (m_hlsCoordinator != nullptr)
        m_hlsCoordinator->setProxyUrlResolver(resolver);
}

/// @brief 更新同时下载上限，并立即尝试补拉排队任务。
/// @note 已在下载的任务不打断；调低上限时只影响后续调度，等活跃数自然回落。
void DownloadManager::setMaxConcurrentDownloads(int max)
{
    // 这里接收的是“实际路数”，不能沿用 clampMode 的 0=智能推荐；
    // 否则误传 0 会让调度上限变成 0，队列停摆。
    const int value = std::clamp(max, DownloadConcurrency::kMin,
                                 DownloadConcurrency::kMax);
    if (value == m_maxConcurrentDownloads)
        return;
    m_maxConcurrentDownloads = value;
    if (!m_shuttingDown)
        pumpQueue();
}

void DownloadManager::setSpeedLimitBytesPerSecond(qint64 bytesPerSecond)
{
    m_rateLimiter.setBytesPerSecond(bytesPerSecond);
    scheduleNotify();
    emit statusMessage(bytesPerSecond > 0
                          ? tr("下载限速已设为 %1").arg(bytesPerSecond / 1024)
                          : tr("已取消下载限速"));
}

/// @brief 把选中的队列任务移动到目标行之前；只调整顺序，不打断在下载的任务。
bool DownloadManager::moveJobs(const QStringList &ids, const QString &beforeId)
{
    if (ids.isEmpty())
        return false;

    QSet<QString> wanted;
    for (const QString &id : ids)
        wanted.insert(id);
    QVector<DownloadJob> moving;
    for (const DownloadJob &job : std::as_const(m_jobs)) {
        if (wanted.contains(job.id) && job.status != DownloadJob::Status::Completed)
            moving.append(job);
    }
    if (moving.isEmpty())
        return false;

    QSet<QString> movingIds;
    for (const DownloadJob &job : std::as_const(moving))
        movingIds.insert(job.id);
    m_jobs.erase(std::remove_if(m_jobs.begin(), m_jobs.end(),
                                [&movingIds](const DownloadJob &job) {
                                    return movingIds.contains(job.id);
                                }),
                 m_jobs.end());

    if (beforeId.isEmpty() || wanted.contains(beforeId)) {
        // 放到未完成队列末尾：第一条已完成记录之前；没有完成记录就放最后。
        int target = m_jobs.size();
        for (int i = 0; i < m_jobs.size(); ++i) {
            if (m_jobs.at(i).status == DownloadJob::Status::Completed) {
                target = i;
                break;
            }
        }
        for (int i = 0; i < moving.size(); ++i)
            m_jobs.insert(target + i, moving.at(i));
    } else {
        int target = indexOf(beforeId);
        if (target < 0)
            target = m_jobs.size();
        for (int i = 0; i < moving.size(); ++i)
            m_jobs.insert(target + i, moving.at(i));
    }
    scheduleSave();
    scheduleNotify();
    pumpQueue();
    return true;
}

int DownloadManager::pauseJobs(const QStringList &ids)
{
    int changed = 0;
    for (const QString &id : ids) {
        if (pauseJob(id))
            ++changed;
    }
    return changed;
}

int DownloadManager::resumeJobs(const QStringList &ids)
{
    int changed = 0;
    for (const QString &id : ids) {
        if (resumeJob(id))
            ++changed;
    }
    return changed;
}

int DownloadManager::removeJobs(const QStringList &ids)
{
    int changed = 0;
    for (const QString &id : ids) {
        if (removeJob(id))
            ++changed;
    }
    return changed;
}

/// @brief 启动时恢复上次未完成任务，并重新填充下载队列。
void DownloadManager::resumePending()
{
    if (m_shuttingDown)
        return;

    bool any = false;
    bool changed = false;
    for (DownloadJob &job : m_jobs) {
        if (job.status != DownloadJob::Status::Paused)
            continue;
        if (job.pausedByUser) {
            // 用户主动暂停的任务不能在下次启动时偷偷续传，必须等“继续下载”。
            if (job.message.isEmpty())
                job.message = tr("已暂停，点击继续下载");
            continue;
        }
        if (job.snapshot) {
            job.status = DownloadJob::Status::Failed;
            job.message = tr("快照任务不自动续传；请重新下载");
            changed = true;
            continue;
        }
        any = true;
        job.message = tr("等待恢复上次未完成的下载");
    }
    if (changed)
        scheduleSave();
    if (any) {
        pumpQueue();
        scheduleNotify();
        scheduleSave();
    }
}

/// @brief 退出前停止全部任务，保留可续传状态并同步落盘。
void DownloadManager::shutdownForExit()
{
    m_shuttingDown = true;
    const QStringList copyIds = m_chunkCopies.keys();
    for (const QString &id : copyIds) {
        const auto it = m_chunkCopies.constFind(id);
        if (it == m_chunkCopies.constEnd())
            continue;
        // 下载目录里的跨盘临时副本必须删掉；暂存区半成品保留供续传。
        cancelChunkCopy(id, it->kind, it->kind == ChunkCopyKind::Publish);
    }

    for (DownloadJob &job : m_jobs) {
        if (job.status != DownloadJob::Status::Downloading)
            continue;

        job.status = DownloadJob::Status::Paused;
        if (job.committed && !job.stagingPath.isEmpty()) {
            job.message = tr("程序退出，已暂停；下次启动继续转封装或写入下载目录");
        } else if (!job.cacheCopySourcePath.isEmpty()) {
            job.message = tr("程序退出，已暂停；下次启动继续从播放缓存生成");
        } else if (!job.seedSourcePath.isEmpty()) {
            job.message = tr("程序退出，已暂停；下次启动继续复用播放缓存");
        } else {
            job.message = tr("程序退出，已暂停；下次启动会自动续传");
        }

        auto taskIt = m_tasks.find(job.id);
        if (taskIt != m_tasks.end() && !taskIt.value().isNull()) {
            DownloadTask *task = taskIt.value().data();
            m_tasks.erase(taskIt);
            task->stopForExit();
        }

        // cache-backed 下载的构建器由协调器唯一持有；退出必须撤销请求并
        // 保留 .video/.audio 续传状态，下次启动才能接着缓存。
        if (m_hlsRequests.contains(job.id))
            stopCacheBuilder(job.id);

        // 两轨缓存已完成、正在合成 MP4：退出时终止 FFmpeg，轨道保留，
        // 下次启动从“合成”阶段重来，不重新下载分片。
        if (m_cacheRemuxes.contains(job.id)) {
            stopCacheCompose(job.id);
            job.message = tr("程序退出，已暂停；下次启动继续从播放缓存合成 MP4");
        }

        auto remuxIt = m_remuxes.find(job.id);
        if (remuxIt != m_remuxes.end()) {
            MediaRemux *remux = remuxIt.value();
            m_remuxes.erase(remuxIt);
            m_remuxOutputs.remove(job.id);
            remux->cancel();
            remux->deleteLater();
            job.message = tr("程序退出，下次启动继续转成 MP4");
        }
    }

    m_saveTimer->stop();
    m_notifyTimer->stop();
    saveNow();
}

/// @brief 删除任务及其半成品文件。
/// @return 删除成功或任务不存在返回 true。
/// @note 正在下载的任务先取消，避免文件句柄仍被占用。
bool DownloadManager::removeJob(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0)
        return false;

    DownloadJob job = m_jobs.at(index);

    // 已完成记录可能还挂着“删除播放缓存/歌词缓存”的清理标记。直接删记录会
    // 让 cleanupPendingCaches() 失去唯一的重试入口，缓存永久留在磁盘。
    // 先尝试清理；清理不掉（例如播放器仍占用正文）时保留记录，交给定时器
    // 重试，而不是静默丢标记。用户下载目录里的成品文件不受影响。
    if (job.status == DownloadJob::Status::Completed
        && (!job.cleanupCachePath.isEmpty() || job.cleanupMediaAndLyrics)) {
        bool changed = false;
        if (!cleanupJobCaches(m_jobs[index], &changed)) {
            if (changed)
                scheduleSave();
            if (!m_cacheCleanupTimer->isActive())
                m_cacheCleanupTimer->start();
            emit statusMessage(tr("缓存仍被占用，已保留下载记录；停止播放后会重试清理"));
            return false;
        }
    }

    // 缓存复制任务没有 DownloadTask，必须单独关句柄并清掉半成品。
    cancelCacheCopy(id, true);
    cancelSeedCopy(id, true);
    cancelPublishCopy(id, true);
    // cache-backed 下载器独立于 m_tasks；停止后保留 media-cache 轨道，
    // 这是播放缓存而不是本任务私有的暂存文件，删除记录不擅自清理。
    stopCacheBuilder(id);
    stopCacheCompose(id);
    // 先断信号、从表里摘掉，再取消：cancel() 会同步发 failed/finished，
    // 虽然已 disconnect，这个顺序也能避免以后加回调时重入 m_tasks/m_jobs。
    if (QPointer<DownloadTask> task = m_tasks.take(id); !task.isNull()) {
        task->disconnect(this);
        task->cancel();
    }

    bool removingRemux = false;
    QString remuxTempPath;
    auto remuxIt = m_remuxes.find(id);
    if (remuxIt != m_remuxes.end()) {
        MediaRemux *remux = remuxIt.value();
        m_remuxes.erase(remuxIt);
        m_remuxOutputs.remove(id);
        remuxTempPath = remux->tempFilePath();
        remux->disconnect(this);
        remux->cancel();
        remux->deleteLater();
        removingRemux = true;
    }

    if (job.status != DownloadJob::Status::Completed) {
        // 只清当前任务自己的半成品。最终文件可能已经被同名任务或用户占用，
        // 这里不再按 job 记录无条件删除最终路径。
        const bool staged = !job.stagingPath.isEmpty();
        QStringList leftovers = {job.partialPath()};
        if (staged) {
            // 暂存任务只删自己的暂存文件；job.filePath 是用户下载目录里的
            // 最终目标，未发布前绝不能碰。
            leftovers.append(job.workPath());
            const QString stagingDir = job.stagingDirectory();
            if (!stagingDir.isEmpty()) {
                QTimer::singleShot(500, this, [stagingDir] {
                    QDir(stagingDir).removeRecursively();
                });
            }
        } else if (removingRemux || (job.hls && job.committed)) {
            // HLS 已完成合并、正在转 MP4 时，TS 是当前任务自己产出的最终文件；
            // 其他状态下最终文件不归本任务，不能碰。
            // 转码失败后 m_remuxes 里已经没有该任务，但仍要看 committed：
            // 否则用户删除失败记录后，任务自己产出的 TS 会永久留在下载目录。
            leftovers.append(job.filePath);
        }
        if (!remuxTempPath.isEmpty())
            leftovers.append(remuxTempPath);
        for (const QString &path : std::as_const(leftovers))
            scheduleRemoveFile(path);
    }

    m_jobs.removeAt(index);
    scheduleSave();
    scheduleNotify();
    emit statusMessage(tr("已移除下载记录"));
    // 移除活动任务后并发槽位已经释放；队列里的 Paused 任务必须马上补位。
    // 用排队调用避免从 finishJob/removeJob 栈内同步重入 startJob。
    QTimer::singleShot(0, this, &DownloadManager::pumpQueue);
    return true;
}

/// @brief 暂停任务：正在下载的立即中止并保留半成品；排队中的直接标记为
///        用户暂停，避免并发槽位空出后被 pumpQueue 自动拉起。
bool DownloadManager::pauseJob(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return false;
    DownloadJob &job = m_jobs[index];
    const bool downloading = job.status == DownloadJob::Status::Downloading;
    const bool queued = job.status == DownloadJob::Status::Paused && !job.pausedByUser;
    if (!downloading && !queued)
        return false;

    if (downloading) {
        // 三种中间阶段都可能正在占用 UI 背后的 I/O：播放缓存种子复制、
        // 完整缓存复制、FFmpeg 转封装。先保留已写入部分并停掉它们。
        cancelSeedCopy(id, false);
        cancelCacheCopy(id, false);
        // 正在跨盘发布时，源文件仍在暂存区；删掉下载目录里的临时副本，
        // 继续后由 startStagedCompletion 重新发布。
        cancelPublishCopy(id, true);
        // cache-backed HLS 的下载器是 HlsCacheBuilder，不是 m_tasks；
        // 先停它并保留 media-cache 轨道续传点。
        stopCacheBuilder(id);
        // 正在从两轨合成 MP4：暂停只丢半成品输出，轨道继续保留。
        stopCacheCompose(id);

        if (m_remuxes.contains(id)) {
            MediaRemux *remux = m_remuxes.take(id);
            m_remuxOutputs.remove(id);
            if (remux != nullptr) {
                remux->cancel();
                remux->deleteLater();
            }
        }

        // DownloadTask::stopForExit() 会补发最后一次 checkpoint 再关闭文件，
        // 不发 failed；直接复用它可以保证暂停后的字节数与磁盘一致。
        if (QPointer<DownloadTask> task = m_tasks.take(id); task != nullptr)
            task->stopForExit();
    }

    job.status = DownloadJob::Status::Paused;
    job.pausedByUser = true;
    job.message = tr("已暂停，点击继续下载");
    scheduleSave();
    scheduleNotify();
    // 无论暂停的是活动任务还是排队任务，都让调度器按新状态重排；
    // 排队任务已被 pausedByUser 挡住，不会被后续空槽位拉起。
    QTimer::singleShot(0, this, &DownloadManager::pumpQueue);
    return true;
}

/// @brief 继续已暂停任务；保留 bytesReceived/分片序号，不从头下载。
bool DownloadManager::resumeJob(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return false;
    DownloadJob &job = m_jobs[index];
    if (job.status != DownloadJob::Status::Paused)
        return false;
    job.pausedByUser = false;
    job.message = tr("等待继续下载");
    scheduleSave();
    scheduleNotify();
    pumpQueue();
    return true;
}

/// @brief 重试失败任务；HLS 无 ENDLIST 时可用 allowIncomplete 快照下载。
/// @return 已重新入队返回 true。
bool DownloadManager::retryJob(const QString &id, bool allowIncomplete)
{
    const int index = indexOf(id);
    if (index < 0)
        return false;
    DownloadJob &job = m_jobs[index];
    if (job.status == DownloadJob::Status::Downloading
        || job.status == DownloadJob::Status::Completed) {
        return false;
    }
    if (allowIncomplete && !job.needsSnapshotConsent)
        return false;

    if (allowIncomplete) {
        // 只有用户在下载管理器里明确确认过，才允许无 ENDLIST 的直播/未知列表
        // 按当前分片下载；这不是普通“重试”的默认行为。
        job.allowIncomplete = true;
        job.needsSnapshotConsent = false;
    }
    if (job.snapshot) {
        // 快照列表可能在两次启动之间已经变化，旧分片序号不能复用。
        job.bytesReceived = 0;
        job.segmentIndex = 0;
        job.segmentCount = 0;
    }
    job.status = DownloadJob::Status::Paused;
    job.pausedByUser = false;
    job.message = allowIncomplete ? tr("已授权按当前分片强制下载，等待开始")
                                  : tr("等待重试");
    pumpQueue();
    scheduleSave();
    scheduleNotify();
    return true;
}

/// @brief 清除已完成/已取消任务记录（不删用户文件）。
void DownloadManager::clearCompleted()
{
    // 先尝试清理这些完成记录挂着的播放缓存/歌词缓存。直接按状态删除会把
    // 带 cleanupCachePath / cleanupMediaAndLyrics 的记录一起丢掉，
    // cleanupPendingCaches() 之后再也找不到清理目标，缓存会永久留在磁盘。
    // 清理失败的记录必须保留，交给定时器继续重试。
    cleanupPendingCaches();
    for (int i = m_jobs.size() - 1; i >= 0; --i) {
        const DownloadJob &job = m_jobs.at(i);
        if (job.status == DownloadJob::Status::Completed
            && job.cleanupCachePath.isEmpty()
            && !job.cleanupMediaAndLyrics) {
            m_jobs.removeAt(i);
        }
    }
    scheduleSave();
    emit jobsChanged();
}

/// @brief 按 id 查任务下标，不存在返回 -1。
int DownloadManager::indexOf(const QString &id) const
{
    for (int i = 0; i < m_jobs.size(); ++i) {
        if (m_jobs.at(i).id == id)
            return i;
    }
    return -1;
}

/// @brief 从磁盘加载任务列表并校正失效状态（文件丢失/路径变化）。
void DownloadManager::load()
{
    QFile file(m_statePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        if (file.exists())
            MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件打不开" << m_statePath;
        return;
    }
    if (file.size() > kMaxStateFileBytes) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件超过上限，拒绝读取" << m_statePath
                                     << file.size() << kMaxStateFileBytes;
        file.close();
        backupCorruptState(m_statePath);
        return;
    }

    const QByteArray payload = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件读取失败" << m_statePath
                                     << file.errorString();
        file.close();
        backupCorruptState(m_statePath);
        return;
    }
    file.close();

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件损坏" << parseError.errorString();
        // 临时文件还在，但续传点/历史会丢；先保留原文件，允许用户手工恢复。
        backupCorruptState(m_statePath);
        return;
    }

    // jobs 不是数组说明状态文件结构已损坏；直接 toArray() 会得到空列表，
    // 随后一次保存就会把用户所有下载记录静默覆盖掉。
    const QJsonValue jobsValue = document.object().value(QStringLiteral("jobs"));
    if (!jobsValue.isArray()) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件缺少 jobs 数组";
        backupCorruptState(m_statePath);
        return;
    }
    const QJsonArray array = jobsValue.toArray();
    QVector<DownloadJob> loaded;
    QSet<QString> seenIds;
    bool changedInLoad = false;
    for (const QJsonValue &value : array) {
        DownloadJob job;
        QString error;
        if (!DownloadJob::fromJson(value.toObject(), &job, &error)) {
            MVP_LOG_WARNING(lcDownloadManager) << "跳过无效下载记录" << error;
            continue;
        }
        // 手工编辑状态文件可能留下重复 id，后续按 id 查找会命中不确定记录。
        if (job.id.isEmpty() || seenIds.contains(job.id)) {
            MVP_LOG_WARNING(lcDownloadManager) << "跳过重复/空 id 下载记录" << job.id;
            continue;
        }
        seenIds.insert(job.id);
        if (job.snapshot
            && (job.status == DownloadJob::Status::Downloading
                || job.status == DownloadJob::Status::Paused)) {
            // 快照列表可能在两次启动之间变化，旧的 HLS 分片序号不能续传。
            // 不自动恢复，保留失败记录让用户重新下载或移除。
            job.status = DownloadJob::Status::Failed;
            // 已经合并出 TS、只是转码阶段退出的记录必须保留 committed，
            // 否则这颗 TS 既不能被重试接着转码，也会在用户移除记录后
            // 永久留在下载目录；未合并完成的记录 committed 本来就是 false。
            job.message = job.committed
                ? tr("快照分片已合并，转码被中断；可重试继续转码，或移除记录")
                : tr("快照任务在退出时中断，不自动续传；请重新下载");
            changedInLoad = true;
        } else if (job.status == DownloadJob::Status::Downloading) {
            job.status = DownloadJob::Status::Paused;
            job.message = tr("上次退出时暂停，正在自动续传");
            // 修正后的状态要落盘，否则下次启动仍读到 Downloading，重复做一次
            // “正在下载→暂停”的修正，状态文件长期与实际运行状态不一致。
            changedInLoad = true;
        }
        loaded.append(job);
    }

    // 状态数组按加入顺序追加，最新记录在尾部；超过上限时从头部删最早的
    // 已完成记录，而不是保留最早 100 条、把刚完成的反而裁掉。
    // 只有确实没有落盘产物的记录才能裁：带缓存清理标记的记录裁掉后
    // cleanupPendingCaches 再也找不到目标；带遗留暂存/半成品的记录裁掉后
    // 文件也会失去唯一入口。清理成功或暂存被回收后，下次启动再正常裁剪。
    int completed = 0;
    for (const DownloadJob &job : std::as_const(loaded)) {
        if (job.status == DownloadJob::Status::Completed)
            ++completed;
    }
    int completedToDrop = completed - kMaxCompletedJobs;
    for (int i = 0; i < loaded.size() && completedToDrop > 0; ) {
        if (loaded.at(i).status == DownloadJob::Status::Completed
            && canTrimForStateLimit(loaded.at(i))) {
            loaded.removeAt(i);
            --completedToDrop;
        } else {
            ++i;
        }
    }
    m_jobs = loaded;

    // 状态文件可被手工编辑；活动任务共用同一目标路径会让两个任务互相覆盖。
    // 载入后给后者重新分配，并丢弃它旧的续传点。
    for (int i = 0; i < m_jobs.size(); ++i) {
        DownloadJob &job = m_jobs[i];
        if (job.status == DownloadJob::Status::Completed
            || job.status == DownloadJob::Status::Failed) {
            continue;
        }
        for (int j = 0; j < i; ++j) {
            const DownloadJob &previous = m_jobs.at(j);
            if (previous.status == DownloadJob::Status::Completed
                || previous.status == DownloadJob::Status::Failed) {
                continue;
            }
            if (!DownloadPaths::pathsReferToSameFile(job.filePath, previous.filePath))
                continue;
            const QFileInfo info(job.filePath);
            const QString reserved =
                reserveFilePath(info.absolutePath(), info.fileName(), job.id);
            if (!reserved.isEmpty() && reserved != job.filePath) {
                // 旧路径仍属于前面那个活动任务（本循环只和前序未完成任务比较），
                // 它的 .mvpdownload 不能删；当前任务改到新路径后从 0 开始，
                // 旧续传点留给原任务继续使用，删掉会让原任务丢失进度。
                job.filePath = reserved;
                job.bytesReceived = 0;
                job.segmentIndex = 0;
                // committed 是针对旧路径的提交标记；目标已改名，不能继续
                // 把新路径当成自己产出过文件。
                job.committed = false;
                job.message = tr("状态文件路径冲突，已重新分配目标文件");
                // 冲突修正必须落盘，否则每次启动都会重新分配一次，任务永远
                // 停在新名字上并反复丢失续传点。
                changedInLoad = true;
            }
            break;
        }
    }

    // 先迁移旧版放在下载目录里的暂存文件，再校验暂存文件是否还存在。
    // 顺序不能反：直接清理会把旧任务的续传字节一起删掉。
    migrateLegacyStagingPaths();
    reconcileStagingState();

    if (changedInLoad)
        scheduleSave();
    MVP_LOG_INFO(lcDownloadManager) << "已载入" << m_jobs.size() << "条下载记录";
}

/// @brief 状态文件超限时，这条记录是否可以只丢历史、不留下孤儿文件。
/// @note 关键不是状态本身，而是记录背后的 `.mvpdownload`、暂存目录或已提交
///       文件。记录一旦被裁掉，就没有任何入口再续传/清理这些文件，所以宁可
///       让保存失败，也不能为了缩小 JSON 静默丢弃仍有落盘产物的任务。
///       已完成记录没有清理标记、没有暂存半成品时可以丢，成品仍在下载目录；
///       失败记录只有磁盘上确实没有半成品时才允许丢；暂停/排队任务一律保留。
bool DownloadManager::canTrimForStateLimit(const DownloadJob &job) const
{
    if (!job.cleanupCachePath.isEmpty() || job.cleanupMediaAndLyrics)
        return false;
    if (job.status != DownloadJob::Status::Completed
        && job.status != DownloadJob::Status::Failed) {
        return false;
    }
    if (QFileInfo::exists(job.partialPath()))
        return false;
    if (!job.stagingPath.isEmpty()) {
        if (QFileInfo::exists(job.stagingPath)
            || QFileInfo::exists(job.stagingPath + QStringLiteral(".mvpdownload"))) {
            return false;
        }
        const QString stagingDir = job.stagingDirectory();
        if (!stagingDir.isEmpty() && QFileInfo::exists(stagingDir))
            return false;
    }
    // 已提交但未完成的失败记录可能只剩最终 TS/MP4 等待重试转码；
    // 丢掉记录会让这颗文件再没有任务负责。
    if (job.status == DownloadJob::Status::Failed && job.committed)
        return false;
    return true;
}

/// @brief 立即同步保存任务列表（原子替换，失败保留旧文件）。
void DownloadManager::saveNow()
{
    if (m_shuttingDown)
        m_saveTimer->stop();

    QDir().mkpath(QFileInfo(m_statePath).absolutePath());

    // 先在副本上试裁剪，只有文件成功提交后才替换 m_jobs。否则写盘失败时
    // 记录已经从内存消失，用户既看不到历史，也失去半成品的续传入口。
    QVector<DownloadJob> jobs = m_jobs;
    auto buildPayload = [&jobs]() {
        QJsonArray array;
        for (const DownloadJob &job : jobs)
            array.append(job.toJson());
        QJsonObject root;
        root.insert(QStringLiteral("version"), 1);
        root.insert(QStringLiteral("jobs"), array);
        return QJsonDocument(root).toJson(QJsonDocument::Indented);
    };

    QByteArray payload = buildPayload();
    bool trimmed = false;
    // 状态文件异常膨胀时优先丢“只有历史、没有落盘产物”的已完成记录，
    // 其次才是无半成品的失败记录。暂停/排队任务和带暂存、`.mvpdownload`、
    // 已提交文件或缓存清理标记的记录一律不裁：否则记录消失后文件会变成
    // 没有任何入口的孤儿（无法续传，也无法再触发清理）。
    while (payload.size() > kMaxStateFileBytes) {
        int victim = -1;
        for (int i = 0; i < jobs.size(); ++i) {
            if (jobs.at(i).status == DownloadJob::Status::Completed
                && canTrimForStateLimit(jobs.at(i))) {
                victim = i;
                break;
            }
        }
        if (victim < 0) {
            for (int i = 0; i < jobs.size(); ++i) {
                if (jobs.at(i).status == DownloadJob::Status::Failed
                    && canTrimForStateLimit(jobs.at(i))) {
                    victim = i;
                    break;
                }
            }
        }
        if (victim < 0)
            break;
        jobs.removeAt(victim);
        trimmed = true;
        payload = buildPayload();
    }

    if (payload.size() > kMaxStateFileBytes) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态超过上限，且没有可安全裁剪的历史"
                                     << payload.size() << kMaxStateFileBytes;
        if (!m_stateLimitWarned) {
            m_stateLimitWarned = true;
            emit statusMessage(
                tr("下载状态超过 16MB 且没有可安全裁剪的历史，本次未保存；"
                   "请先清理已完成记录或检查 Data 目录权限。"));
        }
        return;
    }

    QSaveFile file(m_statePath);
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件无法写入" << file.errorString();
        return;
    }
    const qint64 written = file.write(payload);
    if (written != payload.size()) {
        // 磁盘满/配额不足时 QSaveFile 可能短写；绝不能把截断的 JSON 提交成新状态。
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件写入不完整，已放弃提交"
                                     << written << payload.size() << file.errorString();
        file.cancelWriting();
        return;
    }
    if (!file.commit()) {
        MVP_LOG_WARNING(lcDownloadManager) << "下载状态文件保存失败" << file.errorString();
        return;
    }
    m_stateLimitWarned = false;
    // 只有新状态成功落盘后才真正丢掉被裁剪的记录。
    if (trimmed)
        m_jobs = jobs;
    if (trimmed && !m_shuttingDown)
        emit jobsChanged();
}

/// @brief 把旧版下载目录里的 `.download-cache` 暂存文件迁到应用数据目录。
/// @note 同盘 rename；跨盘才复制，并校验大小。迁移失败时保留旧路径，
///       不能为了“清干净下载目录”把用户几百 MB/几 GB 的续传进度删掉。
void DownloadManager::migrateLegacyStagingPaths()
{
    auto moveFile = [](const QString &from, const QString &to) {
        if (!QFileInfo(from).isFile())
            return true; // 没有源文件不算失败
        if (QFileInfo(to).exists() && !QFile::remove(to))
            return false;
        if (QFile::rename(from, to))
            return true;
        if (QFile::copy(from, to)
            && QFileInfo(to).size() == QFileInfo(from).size()
            && QFile::remove(from)) {
            return true;
        }
        QFile::remove(to);
        return false;
    };

    bool changed = false;
    for (DownloadJob &job : m_jobs) {
        if (job.stagingPath.isEmpty())
            continue;
        const QString path = QDir::fromNativeSeparators(job.stagingPath);
        if (!path.contains(QLatin1String("/.download-cache/")))
            continue;

        const QFileInfo oldInfo(job.stagingPath);
        if (oldInfo.absolutePath().isEmpty()) {
            job.stagingPath.clear();
            changed = true;
            continue;
        }
        const QString oldDir = oldInfo.absolutePath();
        const QString oldBase = oldInfo.filePath();
        const QString oldPartial = oldBase + QStringLiteral(".mvpdownload");
        const QString oldMp4 = oldInfo.absolutePath() + QLatin1Char('/')
                               + oldInfo.completeBaseName() + QStringLiteral(".mp4");

        const QString newBase = stagingPathForJob(job, oldInfo.suffix());
        if (newBase.isEmpty())
            continue;
        const QFileInfo newInfo(newBase);
        const QString newDir = newInfo.absolutePath();
        const QString newPartial = newBase + QStringLiteral(".mvpdownload");
        const QString newMp4 = newInfo.absolutePath() + QLatin1Char('/')
                               + newInfo.completeBaseName() + QStringLiteral(".mp4");
        if (!QDir().mkpath(newDir)) {
            MVP_LOG_WARNING(lcDownloadManager) << "旧下载缓存迁移目录创建失败" << newDir;
            continue;
        }

        const bool hasBase = QFileInfo(oldBase).isFile();
        const bool hasPartial = QFileInfo(oldPartial).isFile();
        const bool hasMp4 = QFileInfo(oldMp4).isFile();
        if (!hasBase && !hasPartial && !hasMp4) {
            // 用户手动删掉了旧缓存：只改路径并清零，后面按全新任务下载。
            job.stagingPath = newBase;
            job.committed = false;
            job.bytesReceived = 0;
            job.segmentIndex = 0;
            job.segmentCount = 0;
            job.message = tr("旧下载缓存已被清理，将重新下载");
            MVP_LOG_INFO(lcDownloadManager) << "旧下载缓存不存在，已重置任务" << job.id;
            changed = true;
            continue;
        }

        bool ok = true;
        if (hasBase && !moveFile(oldBase, newBase)) {
            MVP_LOG_WARNING(lcDownloadManager) << "旧下载缓存迁移失败" << oldBase;
            ok = false;
        }
        if (hasMp4 && !moveFile(oldMp4, newMp4)) {
            MVP_LOG_WARNING(lcDownloadManager) << "旧转封装缓存迁移失败" << oldMp4;
            ok = false;
        }
        if (hasPartial && !hasBase && !moveFile(oldPartial, newPartial)) {
            MVP_LOG_WARNING(lcDownloadManager) << "旧半成品缓存迁移失败" << oldPartial;
            ok = false;
        }

        if (!ok) {
            // 至少保留原 stagingPath，下次仍能从旧位置续传。
            MVP_LOG_WARNING(lcDownloadManager) << "保留旧下载缓存路径等待下次迁移" << job.id;
            continue;
        }

        // 迁移成功：优先接已经转封装好的 MP4，其次接完整 TS/半成品。
        job.stagingPath = QFileInfo(newMp4).isFile() ? newMp4 : newBase;
        // 完整文件已经搬到新位置后，旧目录里残留的 partial 没有意义。
        if (hasBase)
            QFile::remove(oldPartial);
        QDir(oldDir).removeRecursively();
        changed = true;
        MVP_LOG_INFO(lcDownloadManager) << "已迁移旧下载缓存" << oldDir << "->" << newDir;
    }
    if (changed)
        scheduleSave();
}

/// @brief 暂存文件被外部删除时同步清零续传点，避免显示与实际进度脱节。
void DownloadManager::reconcileStagingState()
{
    bool changed = false;
    for (DownloadJob &job : m_jobs) {
        if (job.stagingPath.isEmpty()
            || job.status == DownloadJob::Status::Completed)
            continue;
        // 缓存种子/完整缓存复制还没开始写暂存文件时，不能把进度误判为丢失。
        if (!job.seedSourcePath.isEmpty() || !job.cacheCopySourcePath.isEmpty())
            continue;

        const QFileInfo baseInfo(job.stagingPath);
        const QString partial = job.stagingPath + QStringLiteral(".mvpdownload");
        const QString stagedMp4 = baseInfo.absolutePath() + QLatin1Char('/')
                                  + baseInfo.completeBaseName() + QStringLiteral(".mp4");
        const bool hasStaged = baseInfo.isFile() || QFileInfo(partial).isFile()
                               || QFileInfo(stagedMp4).isFile();
        if (hasStaged)
            continue;
        if (job.bytesReceived <= 0 && job.segmentIndex <= 0 && !job.committed)
            continue;

        job.committed = false;
        job.bytesReceived = 0;
        job.segmentIndex = 0;
        job.segmentCount = 0;
        job.message = tr("下载缓存已被清理，将从头下载");
        changed = true;
        MVP_LOG_INFO(lcDownloadManager) << "暂存文件不存在，已重置下载进度" << job.id;
    }
    if (changed)
        scheduleSave();
}

/// @brief 清掉旧版本遗留在下载目录里的 `.download-cache` 暂存目录。
/// @note 只删除本应用固定命名的子目录，不扫描/删除用户下载的文件本身。
void DownloadManager::cleanLegacyDownloadCaches()
{
    const QString root = AppSettings::downloadDir();
    if (root.trimmed().isEmpty())
        return;

    QStringList parents;
    parents << root
            << DownloadPaths::mediaDirectory(root, false)
            << DownloadPaths::mediaDirectory(root, true);
    // 队列里可能还保留着用户以前改过下载目录时的任务路径。
    for (const DownloadJob &job : m_jobs)
        parents << QFileInfo(job.filePath).absolutePath();

    // 升级前已经开始的任务，stagingPath 仍然指向下载目录里的旧暂存区；
    // 直接整棵删除会丢掉续传进度。这里只清掉没有被任何任务引用的目录，
    // 旧任务完成后会在发布阶段自行删除自己的暂存目录。
    QSet<QString> preserved;
    for (const DownloadJob &job : m_jobs) {
        if (!job.stagingPath.isEmpty())
            preserved.insert(QFileInfo(job.stagingPath).absolutePath());
    }

    parents.removeDuplicates();
    for (const QString &parent : parents) {
        const QString legacy = QDir(parent).filePath(QStringLiteral(".download-cache"));
        if (!QFileInfo::exists(legacy))
            continue;
        const QDir legacyDir(legacy);
        const QStringList children =
            legacyDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        bool removedAny = false;
        for (const QString &child : children) {
            const QString childPath = legacyDir.filePath(child);
            if (preserved.contains(QDir::cleanPath(childPath)))
                continue;
            if (!QDir(childPath).removeRecursively()) {
                MVP_LOG_WARNING(lcDownloadManager) << "旧版下载暂存目录清理失败" << childPath;
                continue;
            }
            removedAny = true;
            MVP_LOG_INFO(lcDownloadManager) << "已清理旧版下载暂存目录" << childPath;
        }
        if (removedAny && legacyDir.isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot))
            QDir().rmdir(legacy);
    }
}

/// @brief 清理单条已完成下载记录挂着的播放缓存与歌词缓存。
/// @param job 目标记录；清理成功的标记会被就地清空。
/// @param changed 任一标记被清空时置为 true，供调用方决定是否落盘。
/// @return 所有标记都清理成功返回 true；仍有缓存被占用返回 false。
bool DownloadManager::cleanupJobCaches(DownloadJob &job, bool *changed)
{
    bool ok = true;

    if (!job.cleanupCachePath.isEmpty()) {
        const QString path = job.cleanupCachePath;
        // 旧版本/手工编辑/缓存根变更可能留下根外路径。removeCachePath()
        // 对这类路径永远返回 false，若继续保留标记，记录会每 10 秒重试
        // 且用户无法移除。这里只丢弃失效标记，绝不删除根外文件。
        if (!MediaCache::isManagedCachePath(path)) {
            MVP_LOG_WARNING(lcDownloadManager) << "下载记录的缓存清理路径已失效，丢弃标记"
                                         << path;
            job.cleanupCachePath.clear();
            if (changed != nullptr)
                *changed = true;
        } else {
            // HLS 影视的正文是无后缀 MP4，退出时可能还没有正文，只剩
            // media.ts/.mvpdownload 和续传状态。不能因为正文不存在就直接
            // 跳过，否则下载完成后这些半成品会永久留在 media-cache。
            if (MediaCache::removeCachePath(path)) {
                job.cleanupCachePath.clear();
                if (changed != nullptr)
                    *changed = true;
                MVP_LOG_INFO(lcDownloadManager) << "已删除下载对应的播放缓存" << path;
            } else {
                // Windows 上播放器持有正文句柄时删除会失败；保留精确路径，
                // 后面按条目身份补扫并配合定时重试。
                ok = false;
            }
        }
    }

    if (job.cleanupMediaAndLyrics) {
        // 按条目身份补扫一遍：普通网络下载没有 cacheCopySourcePath /
        // seedCacheBodyPath，但播放时可能已经生成了完整或半成品缓存；
        // 只依赖“本次是否复用缓存”会漏掉这种场景。歌词缓存与播放缓存
        // 分属两个目录，必须分别删除。
        const bool mediaOk = MediaCache::removeForItem(job.item);
        const bool lyricsOk = LyricsCache::removeForItem(job.item);
        if (mediaOk && lyricsOk) {
            job.cleanupMediaAndLyrics = false;
            if (changed != nullptr)
                *changed = true;
            MVP_LOG_INFO(lcDownloadManager) << "已清理下载条目对应的播放缓存与歌词缓存"
                                      << job.item.displayName();
        } else {
            ok = false;
        }
    }

    return ok;
}

/// @brief 清理已完成任务遗留的播放缓存，避免缓存与下载各存一份。
void DownloadManager::cleanupPendingCaches()
{
    bool changed = false;
    bool pending = false;

    for (DownloadJob &job : m_jobs) {
        if (job.cleanupCachePath.isEmpty() && !job.cleanupMediaAndLyrics)
            continue;

        bool jobChanged = false;
        if (!cleanupJobCaches(job, &jobChanged))
            pending = true;
        if (jobChanged)
            changed = true;
    }

    if (changed) {
        scheduleSave();
        if (!m_shuttingDown)
            emit jobsChanged();
    }

    if (pending && !m_shuttingDown) {
        if (!m_cacheCleanupTimer->isActive())
            m_cacheCleanupTimer->start();
    } else {
        m_cacheCleanupTimer->stop();
    }
}

/// @brief 合并短时间内的多次变更，延迟一次落盘。
void DownloadManager::scheduleSave()
{
    if (!m_shuttingDown)
        m_saveTimer->start();
}

/// @brief 合并短时间内的状态变化，延迟一次界面通知。
void DownloadManager::scheduleNotify()
{
    if (!m_notifyTimer->isActive())
        m_notifyTimer->start();
}

/// @brief 每 500ms 刷新一次各任务速度；没有新字节时逐步归零。
/// @note 只处理正在下载的任务。暂停、完成、失败立即清零，避免界面继续显示
///       退出前的旧速度。
void DownloadManager::sampleTransferSpeeds()
{
    if (m_shuttingDown)
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool changed = false;
    QSet<QString> active;
    for (DownloadJob &job : m_jobs) {
        if (job.status != DownloadJob::Status::Downloading) {
            m_speedStates.remove(job.id);
            if (job.bytesPerSecond != 0) {
                job.bytesPerSecond = 0;
                changed = true;
            }
            continue;
        }
        active.insert(job.id);
        if (noteTransferSample(job, job.bytesReceived, now))
            changed = true;
    }

    for (auto it = m_speedStates.begin(); it != m_speedStates.end();) {
        if (!active.contains(it.key()))
            it = m_speedStates.erase(it);
        else
            ++it;
    }

    if (changed)
        emit jobsChanged();
}

/// @brief 用累计字节和真实时间差估算速度，避免 HLS 整段落盘造成假尖峰。
/// @return 任务速度字段是否发生变化。
bool DownloadManager::noteTransferSample(DownloadJob &job, qint64 bytes, qint64 nowMs)
{
    TransferRate &state = m_speedStates[job.id];
    state.sample(bytes, nowMs);
    if (job.bytesPerSecond == state.bytesPerSecond())
        return false;
    job.bytesPerSecond = state.bytesPerSecond();
    return true;
}

/// @brief 延迟删除文件（Windows 上句柄释放可能滞后，按次数重试）。
void DownloadManager::scheduleRemoveFile(const QString &path, int attempt)
{
    if (path.isEmpty() || !QFileInfo::exists(path))
        return;
    if (QFile::remove(path))
        return;
    if (attempt >= 3) {
        MVP_LOG_WARNING(lcDownloadManager) << "移除下载任务时无法删除临时文件" << path;
        return;
    }
    // Windows 上 QFile/QNetworkReply 刚 close 时句柄可能尚未释放。
    // 把重试放到事件循环，避免在 UI 线程里 msleep 造成可见卡顿。
    QTimer::singleShot(25 * (attempt + 1), this, [this, path, attempt] {
        // 延迟窗口内用户可能移除旧任务后立刻重新下载同一目标；
        // 新任务已经占用或已经完成这个路径时都不能再按旧任务的所有权删除。
        if (isPathOwnedByAnyJob(path)) {
            MVP_LOG_INFO(lcDownloadManager) << "延迟删除跳过：路径已属于现有任务" << path;
            return;
        }
        scheduleRemoveFile(path, attempt + 1);
    });
}

/// @brief 在并发上限内启动排队任务。
void DownloadManager::pumpQueue()
{
    if (m_shuttingDown)
        return;

    while (activeCount() < m_maxConcurrentDownloads) {
        QString nextId;
        for (const DownloadJob &job : std::as_const(m_jobs)) {
            if (job.status != DownloadJob::Status::Paused || job.pausedByUser)
                continue;
            if (m_tasks.contains(job.id) || m_remuxes.contains(job.id))
                continue;
            nextId = job.id;
            break;
        }
        if (nextId.isEmpty())
            break;
        // 先占住“正在下载”状态，再启动；这样暂停后遗留的排队 startJob
        // 看到 Paused 会直接退出，不会再偷偷把任务拉起来。
        const int nextIndex = indexOf(nextId);
        if (nextIndex >= 0)
            m_jobs[nextIndex].status = DownloadJob::Status::Downloading;
        startJob(nextId);
        // startJob 可能因为文件已写完而立即 Completed，也可能转入 remux；
        // 继续循环直到达到并发上限为止。
    }
}

/// @brief 所有下载任务的暂存路径；统一放在应用数据目录，和下载目录分开。
/// @note 暂存目录按任务 id 隔离；发布时若跨盘不能 rename，会走异步复制，
///       避免把大文件复制卡在界面线程。
QString DownloadManager::stagingPathForJob(const DownloadJob &job,
                                           const QString &suffix) const
{
    const QFileInfo finalInfo(job.filePath);
    if (job.id.isEmpty() || finalInfo.absolutePath().isEmpty())
        return QString();
    const QString dir = StoragePaths::dataFile(QStringLiteral("download-cache"))
                        + QLatin1Char('/') + job.id;
    QString tail = suffix.trimmed();
    if (!tail.isEmpty() && !tail.startsWith(QLatin1Char('.')))
        tail.prepend(QLatin1Char('.'));
    if (tail == QLatin1String("."))
        tail.clear();
    return dir + QLatin1Char('/') + finalInfo.completeBaseName() + tail;
}

/// @brief 启动单个任务：建 DownloadTask、接进度/检查点/结果信号。
/// @note 启动失败必须落盘 Failed 并通知界面，不能只改内存状态。
void DownloadManager::startJob(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return;
    if (m_tasks.contains(id) || m_remuxes.contains(id)
        || m_hlsRequests.contains(id) || m_cacheRemuxes.contains(id))
        return;

    DownloadJob &job = m_jobs[index];
    if (job.status == DownloadJob::Status::Completed
        || job.status == DownloadJob::Status::Paused)
        return;

    // 旧状态文件里也可能留下两条指向同一目标的任务。真正启动前再校验一次，
    // 给后来者换新名字并从头下载，避免两个任务交错写同一个半成品。
    if (isPathReserved(job.filePath, job.id)) {
        const QFileInfo info(job.filePath);
        const QString reserved =
            reserveFilePath(info.absolutePath(), info.fileName(), job.id);
        if (!reserved.isEmpty() && reserved != job.filePath) {
            MVP_LOG_WARNING(lcDownloadManager) << "下载目标与其他任务冲突，重新分配"
                                        << job.filePath << "->" << reserved;
            job.filePath = reserved;
            job.bytesReceived = 0;
            job.segmentIndex = 0;
            job.message = tr("目标文件名冲突，已重新分配并从头下载");
        }
    }

    // cache-backed HLS 的阶段与旧暂存链路不同：两轨缓存、直接合成 MP4、
    // 发布分别处理，不能落进下面的整段 TS 恢复逻辑。
    if (job.cacheBacked) {
        startCacheBackedJob(id);
        return;
    }

    // 影视 HLS 统一走暂存区：退出时可能停在“已下完待转封装”或“待发布”，
    // 先恢复这两个阶段，不能重新拉整段网络。
    if (!job.stagingPath.isEmpty()) {
        if (job.committed) {
            startStagedCompletion(id);
            return;
        }
        if (!job.seedSourcePath.isEmpty() && job.seedBytes > 0) {
            if (startSeedCopy(id))
                return;
            // 种子源被手动删掉时退回网络；暂存区里已复制的部分仍可由
            // DownloadTask 按记录字节截断后继续使用，不能直接清空。
            job.bytesReceived = job.seedBytes;
            job.segmentIndex = job.seedSegmentIndex;
            job.hlsFingerprint = job.seedFingerprint;
            job.seedSourcePath.clear();
            job.message = tr("播放缓存源已不存在，改为网络继续下载");
            MVP_LOG_WARNING(lcDownloadManager) << "播放缓存种子不可用，退回网络" << id;
        }
    }

    // 上次可能已经把最终文件写完，只是状态没来得及落盘。只有本任务确实
    // 成功提交过（committed）且文件大小与记录一致时才认这个文件；否则可能
    // 是用户后来自建/替换的同名文件，不能当成自己的 TS 去转 MP4 再删掉。
    const qint64 committedSize = QFileInfo(job.filePath).size();
    if (job.committed && committedSize > 0 && job.bytesReceived > 0
        && committedSize == job.bytesReceived) {
        job.bytesReceived = QFileInfo(job.filePath).size();
        if (job.hls && !job.filePath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
            job.status = DownloadJob::Status::Downloading;
            job.message = tr("正在合成 MP4");
            startRemux(id);
        } else {
            finishJob(id, job.filePath, true, tr("下载完成"));
        }
        return;
    }

    // 走到这里说明 committed 记录对不上磁盘文件：文件被删、被改大小，或
    // 同名文件已被用户替换。接下来要重新下载/截断写目标路径，旧的提交标记
    // 已经失效；必须清掉，否则这次失败后用户“移除记录”会删掉不属于本任务
    // 的同名文件。
    job.committed = false;

    const QString partial(job.partialPath());
    if (job.snapshot) {
        // 快照任务每次重试都从头下载：列表没有 ENDLIST，分片序号跨次启动
        // 不再可信；openTargetFile() 会在续传点为 0 时截掉旧临时文件。
        job.bytesReceived = 0;
        job.segmentIndex = 0;
        job.segmentCount = 0;
    } else if (!QFileInfo::exists(partial)) {
        // 临时文件没了，上面的续传点也失效，必须从零开始。
        job.bytesReceived = 0;
        job.segmentIndex = 0;
    }

    // 缓存复制任务没有 HTTP 下载语义；重启后必须继续复制缓存源，
    // 否则原 URL 需要播放缓存/签名时会失败，或重复下载整段。
    if (!job.cacheCopySourcePath.isEmpty()) {
        job.status = DownloadJob::Status::Downloading;
        job.message = tr("正在从播放缓存生成下载文件");
        if (startCacheCopy(id, job.cacheCopySourcePath)) {
            scheduleSave();
            scheduleNotify();
            return;
        }
        job.status = DownloadJob::Status::Failed;
        job.message = tr("播放缓存已不存在，无法继续生成下载文件");
        scheduleSave();
        scheduleNotify();
        return;
    }

    job.status = DownloadJob::Status::Downloading;
    job.message = job.hls
        ? (job.segmentIndex > 0
           ? tr("正在校验播放缓存并继续下载")
           : tr("正在解析播放列表"))
        : tr("正在下载");

    // 暂存目录按任务 id 分离，首次启动前必须确保父目录存在，否则
    // DownloadTask 打开半成品会直接失败。
    if (!job.stagingPath.isEmpty()
        && !QDir().mkpath(QFileInfo(job.stagingPath).absolutePath())) {
        job.status = DownloadJob::Status::Failed;
        job.message = tr("无法创建下载暂存目录");
        scheduleSave();
        scheduleNotify();
        emit statusMessage(job.message);
        return;
    }

    DownloadTask *task = DownloadTask::start(m_http, job.url, job.workPath(),
                                             job.headers, this);
    if (task == nullptr) {
        job.status = DownloadJob::Status::Failed;
        job.message = tr("无法启动下载任务");
        // 任务启动失败时也要把 Failed 状态落盘并通知界面，否则会一直停在
        // “正在下载”，重启前也看不到失败原因。
        scheduleSave();
        scheduleNotify();
        emit statusMessage(job.message);
        return;
    }
    task->setMaxBytes(job.maxBytes > 0 ? job.maxBytes : NetLimits::kDownloadBytes);
    task->setRateLimiter(&m_rateLimiter);
    task->setAllowIncompletePlaylist(job.allowIncomplete);
    // 手动 HLS 下载与播放/后台整段缓存共用同一个流转代理分片缓存：
    // 已缓存分片直接命中，未缓存分片由代理统一排队，避免下载先跑一段、
    // 后台缓存再回源同一段。identity 必须和 HlsCacheBuilder 完全一致。
    if (m_hlsProxyUrlResolver && job.item.isValid()) {
        const QUrl origin = job.item.sourceOrigin.isValid()
                                    && !job.item.sourceOrigin.host().isEmpty()
                                ? job.item.sourceOrigin
                                : HeaderPolicy::originFromHeaders(job.headers);
        const QString identity = MediaCache::cacheIdentity(job.item);
        if (!identity.isEmpty()) {
            task->setHlsSegmentUrlMapper(
                [resolver = m_hlsProxyUrlResolver, headers = job.headers,
                 identity, origin](const QUrl &segmentUrl) {
                    return resolver(segmentUrl, headers, QString(), identity, origin);
                });
        }
    }
    // 刚开始写盘前允许按条目里的其他线路换线：网页源的首选地址可能是
    // 播放页/占位 mp4，播放器能靠备用 m3u8 播放，下载不能只试第一条。
    QVector<QUrl> sourceCandidates;
    QSet<QString> sourceKeys;
    const auto addSource = [&sourceCandidates, &sourceKeys](const QUrl &url) {
        if (url.isEmpty() || !url.isValid() || url.isRelative())
            return;
        const QString key = url.toString(QUrl::FullyEncoded);
        if (sourceKeys.contains(key))
            return;
        sourceKeys.insert(key);
        sourceCandidates.append(url);
    };
    addSource(job.url);
    for (const QUrl &candidate : playbackCandidateUrls(job.item))
        addSource(candidate);
    task->setSourceCandidates(sourceCandidates);
    task->setResumeState(job.snapshot ? 0 : job.bytesReceived,
                         job.snapshot ? 0 : job.segmentIndex, job.hls);
    if (job.hls)
        task->setResumeFingerprint(job.hlsFingerprint);

    // 源站地址由 Provider 写入条目；旧记录没有该字段时退回 Referer/Origin。
    const QUrl origin = job.item.sourceOrigin.isValid() && !job.item.sourceOrigin.host().isEmpty()
                            ? job.item.sourceOrigin
                            : HeaderPolicy::originFromHeaders(job.headers);
    task->setOriginUrl(origin);
    task->setPathResolver([this, id](const QString &desired) {
        const QFileInfo info(desired);
        const QString reserved =
            reserveFilePath(info.absolutePath(), info.fileName(), id);
        return reserved.isEmpty() ? desired : reserved;
    });
    m_tasks.insert(id, task);

    connect(task, &DownloadTask::targetPathChanged, this,
            [this, id](const QString &path, bool hls) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                // 这里只会发生在普通链接被识别成 HLS 后改后缀。下载任务
                // 已经把旧半成品连同字节一起改到新路径，续传点和分片序号
                // 仍然有效；此处清零会让进程在下一分片检查点前崩溃时丢掉进度。
                // 真正的“换名从头下载”由 startJob 的冲突分支显式清零。
                if (j.stagingPath.isEmpty())
                    j.filePath = path;
                else
                    j.stagingPath = path;
                j.hls = hls;
                scheduleSave();
                scheduleNotify();
            });

    connect(task, &DownloadTask::sourceChanged, this,
            [this, id](const QUrl &url, bool hls) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                j.url = url;
                j.hls = hls;
                scheduleSave();
            });

    connect(task, &DownloadTask::snapshotAccepted, this,
            [this, id](const QString &reason) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                j.snapshot = true;
                j.needsSnapshotConsent = false;
                j.message = reason;
                scheduleSave();
                scheduleNotify();
            });

    connect(task, &DownloadTask::snapshotConsentRequired, this,
            [this, id](const QString &) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                j.needsSnapshotConsent = true;
                scheduleSave();
                scheduleNotify();
            });

    connect(task, &DownloadTask::playlistFingerprint, this,
            [this, id](const QString &fingerprint) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                m_jobs[i].hlsFingerprint = fingerprint;
                scheduleSave();
            });

    connect(task, &DownloadTask::progress, this,
            [this, id](qint64 received, qint64 total) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                if (j.hls) {
                    j.segmentIndex = int(received);
                    j.segmentCount = int(total);
                    j.message = j.snapshot
                        ? tr("正在下载 %1/%2 分片（兼容模式，快照可能不完整）")
                              .arg(received)
                              .arg(total)
                        : tr("正在下载 %1/%2 分片（兼容模式）").arg(received).arg(total);
                } else {
                    j.bytesReceived = received;
                    j.bytesTotal = total;
                    j.message = tr("正在下载");
                }
                noteTransferSample(j, j.bytesReceived,
                                   QDateTime::currentMSecsSinceEpoch());
                scheduleNotify();
            });

    connect(task, &DownloadTask::checkpoint, this,
            [this, id](qint64 bytes, int segmentIndex, int segmentCount) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                j.bytesReceived = bytes;
                if (segmentCount >= 0) {
                    j.segmentIndex = segmentIndex;
                    j.segmentCount = segmentCount;
                }
                scheduleSave();
            });

    connect(task, &DownloadTask::succeeded, this,
            [this, id](const QString &path) {
                const int i = indexOf(id);
                if (i < 0)
                    return;
                DownloadJob &j = m_jobs[i];
                const qint64 downloadedBytes = QFileInfo(path).size();
                const bool staged = !j.stagingPath.isEmpty();
                if (staged) {
                    j.stagingPath = path;
                    j.bytesReceived = downloadedBytes;
                    j.bytesTotal = downloadedBytes;
                    // 暂存文件已经完整；发布可能是跨盘异步复制，期间退出
                    // 必须能按 committed 直接重新发布，不能重新拉网络。
                    j.committed = true;
                    if (j.hls) {
                        if (path.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
                            // fMP4 HLS 合并结果已经是 MP4；直接发布到下载目录。
                            QString published;
                            if (publishStagedFile(id, path, &published))
                                finishJob(id, published, true, tr("下载完成（MP4）"));
                            else
                                finishJob(id, j.filePath, false,
                                          tr("缓存已完成，但无法写入下载目录"));
                            return;
                        }
                        // 转封装期间退出可直接恢复，不必重新下载。
                        j.status = DownloadJob::Status::Downloading;
                        j.message = j.snapshot
                            ? tr("正在合成 MP4（当前分片快照）")
                            : tr("正在合成 MP4");
                        scheduleSave();
                        startRemux(id);
                        return;
                    }
                    QString published;
                    if (publishStagedFile(id, path, &published))
                        finishJob(id, published, true, tr("下载完成"));
                    else
                        finishJob(id, j.filePath, false,
                                  tr("缓存已完成，但无法写入下载目录"));
                    return;
                }

                j.filePath = path;
                j.bytesReceived = downloadedBytes;
                j.bytesTotal = j.bytesReceived;
                if (j.hls) {
                    if (path.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
                        // fMP4 HLS 合并结果已经是 MP4，再转一次只会多一次无意义拷贝。
                        finishJob(id, path, true, tr("下载完成（MP4）"));
                        return;
                    }
                    // 进入 remux 前先把自己产出的 TS 记成 committed；
                    // 否则转码期间退出，重启会误判为“还没下载”，重新拉整段 HLS。
                    j.committed = true;
                    j.status = DownloadJob::Status::Downloading;
                    j.message = j.snapshot
                        ? tr("正在合成 MP4（当前分片快照）")
                        : tr("正在合成 MP4");
                    scheduleSave();
                    startRemux(id);
                } else {
                    finishJob(id, path, true, tr("下载完成"));
                }
            });

    connect(task, &DownloadTask::failed, this,
            [this, id](const QString &message) {
                const int i = indexOf(id);
                if (i < 0 || m_shuttingDown)
                    return;
                DownloadJob &j = m_jobs[i];
                j.status = DownloadJob::Status::Failed;
                j.message = message;
                scheduleSave();
                scheduleNotify();
                emit statusMessage(tr("下载失败：%1").arg(message));
                pumpQueue();
            });

    connect(task, &DownloadTask::finished, this, [this, id] {
        m_tasks.remove(id);
        scheduleSave();
        scheduleNotify();
    });

    scheduleSave();
    scheduleNotify();
}

/// @brief 撤销 cache-backed 下载请求；保留 media-cache 轨道与续传点。
void DownloadManager::stopCacheBuilder(const QString &id)
{
    if (!m_hlsRequests.remove(id))
        return;
    if (m_hlsCoordinator != nullptr)
        m_hlsCoordinator->cancelRequest(id);
}

/// @brief 启动 cache-backed HLS 下载：两轨缓存完成 → 直接合成 MP4 → 发布。
/// @note 下载过程中 download-cache 不出现整段 TS；缓存器只写 media-cache
///       两轨，完成后再由本管理器用轨道合成最终 MP4，不再复制 media-cache
///       正文，也不额外生成一份缓存 MP4。完整播放缓存已存在时直接复用正文，
///       不重新下载两轨。
void DownloadManager::startCacheBackedJob(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return;
    DownloadJob &job = m_jobs[index];
    if (m_hlsRequests.contains(id) || m_cacheRemuxes.contains(id))
        return;

    // 旧版本留下的 committed 成品：只有记录过最终字节数且磁盘一致才认。
    // 同时复核单文件上限，避免旧版本超限发布留下的成品被当成成功延续。
    const qint64 finalSize = QFileInfo(job.filePath).size();
    if (job.committed && job.bytesReceived > 0 && finalSize == job.bytesReceived) {
        if (finalSize > effectiveDownloadLimit(job)) {
            job.committed = false;
            job.bytesReceived = 0;
            job.bytesTotal = -1;
            finishJob(id, job.filePath, false, tr("最终文件超过单文件下载上限"));
        } else {
            finishJob(id, job.filePath, true, tr("下载完成"));
        }
        return;
    }

    // 合成已完成但尚未发布（例如退出发生在 rename 与 publish 之间）。
    if (job.stagingPath.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)) {
        if (!isValidStagingPath(job, job.stagingPath, QStringLiteral("mp4"))) {
            job.stagingPath.clear();
            scheduleSave();
        } else if (QFileInfo(job.stagingPath).size() > 0) {
            startStagedCompletion(id);
            return;
        }
    }

    // 两轨路径已持久化：退出/暂停发生在合成阶段时，不再拉播放列表，
    // 直接从已有缓存轨道继续合成。路径必须仍属于本任务缓存目录，
    // 防止状态文件被编辑后拿根外文件合成。
    if (!job.cacheVideoPath.isEmpty() || !job.cacheAudioPath.isEmpty()) {
        const bool videoOk = isValidCacheTrackPath(job, job.cacheVideoPath, true);
        const bool audioOk = !job.cacheHasAudio
                             || isValidCacheTrackPath(job, job.cacheAudioPath, false);
        const bool subtitleOk = job.cacheSubtitlePath.isEmpty()
                                || isValidCacheSubtitlePath(job, job.cacheSubtitlePath);
        if (!videoOk || !audioOk) {
            job.cacheVideoPath.clear();
            job.cacheAudioPath.clear();
            job.cacheHasAudio = false;
            job.cacheSubtitlePath.clear();
            job.cacheSubtitleLanguage.clear();
            job.cacheSubtitleName.clear();
            scheduleSave();
        } else {
            if (!subtitleOk) {
                // 字幕丢了不影响主视频；清掉路径后按无字幕继续合成。
                job.cacheSubtitlePath.clear();
                job.cacheSubtitleLanguage.clear();
                job.cacheSubtitleName.clear();
                scheduleSave();
            }
            if (startCacheCompose(id, job.cacheVideoPath, job.cacheAudioPath,
                                  job.cacheHasAudio, job.cacheSubtitlePath,
                                  job.cacheSubtitleLanguage, job.cacheSubtitleName))
                return;
        }
    }

    // 旧版本 cache-copy 现场：继续用旧逻辑收尾，避免用户未完成任务丢失。
    if (!job.cacheCopySourcePath.isEmpty()) {
        if (QFileInfo(job.cacheCopySourcePath).isFile()) {
            job.status = DownloadJob::Status::Downloading;
            job.cachePercent = -1;
            job.message = tr("正在从播放缓存生成下载文件");
            if (!startCacheCopy(id, job.cacheCopySourcePath))
                finishJob(id, job.filePath, false, tr("无法继续从播放缓存复制下载文件"));
            return;
        }
        job.cacheCopySourcePath.clear();
        job.stagingPath.clear();
        job.bytesReceived = 0;
        job.bytesTotal = -1;
    }

    // 用解析前地址还原播放缓存身份，避免网页条目解析成 m3u8 后另建一个
    // " (2)" 缓存目录，导致下载与播放各存一份。
    MediaItem cacheItem = job.item;
    if (job.cacheAliasUrl.isValid() && !job.cacheAliasUrl.isEmpty()) {
        cacheItem.url = job.cacheAliasUrl;
        cacheItem.alternateUrls.clear();
    }

    // 播放缓存已经完整：直接复制为下载文件，不重新拉两轨，也不在
    // download-cache 里再留一份完整正文。HLS 影视直接写最终目录的
    // `.mvpdownload`，复制完成后原子改名。
    const QString completeCache = MediaCache::completeFileForItem(cacheItem);
    if (!completeCache.isEmpty() && MediaCache::isManagedCachePath(completeCache)
        && QFileInfo(completeCache).isFile()
        && QFileInfo(completeCache).size() > 0
        && QFileInfo(completeCache).size() <= effectiveDownloadLimit(job)) {
        job.cacheCopySourcePath = completeCache;
        job.stagingPath.clear();
        job.cachePercent = -1;
        job.bytesReceived = 0;
        job.bytesTotal = QFileInfo(completeCache).size();
        job.committed = false;
        job.message = tr("正在从完整播放缓存生成下载文件");
        scheduleSave();
        if (startCacheCopy(id, completeCache))
            return;
        job.cacheCopySourcePath.clear();
        job.stagingPath.clear();
        job.bytesReceived = 0;
        job.bytesTotal = -1;
        scheduleSave();
    }

    // 快照/无 ENDLIST 任务不能用 HlsCacheBuilder（它只缓存完整 VOD），
    // 保留旧的强制下载链路。没有 FFmpeg 时也必须回退：新链路需要合成
    // 两轨，缺工具会在缓存完整后失败，旧链路至少能直接把 TS 交给用户。
    if (job.allowIncomplete || !DownloadTask::looksLikeHls(job.url)
        || !MediaRemux::isAvailable()) {
        fallbackCacheBackedToLegacy(
            id, !MediaRemux::isAvailable() ? tr("没有找到 FFmpeg，改用分片下载")
                                           : tr("改用分片下载"));
        return;
    }

    HlsCacheCoordinator::Options options;
    options.tracksOnly = true;
    options.preferHighestVariant = true;
    options.maxBytes = job.maxBytes;
    options.rateLimiter = &m_rateLimiter;

    job.status = DownloadJob::Status::Downloading;
    job.cachePercent = 0;
    // HLS 缓存协调器严格串行：先显示排队，等 requestStarted 才切到下载中。
    job.message = tr("排队中：等待影视缓存空闲");
    job.cacheVideoPath.clear();
    job.cacheAudioPath.clear();
    job.cacheHasAudio = false;
    if (!job.cacheSubtitlePath.isEmpty())
        QFile::remove(job.cacheSubtitlePath);
    job.cacheSubtitlePath.clear();
    job.cacheSubtitleLanguage.clear();
    job.cacheSubtitleName.clear();
    job.cacheCopySourcePath.clear();
    job.committed = false;
    scheduleSave();

    // 先登记请求再通知界面。jobsChanged 的槽可能同步暂停/移除任务；
    // 若先发信号后登记，任务已被停掉仍会向协调器提交一个孤儿请求。
    m_hlsRequests.insert(id);
    if (m_hlsCoordinator == nullptr
        || !m_hlsCoordinator->requestDownload(id, cacheItem, job.url, options)) {
        // 协调器已退出或拒绝接收：退回原有暂存 TS 链路，保证下载入口不失效。
        m_hlsRequests.remove(id);
        fallbackCacheBackedToLegacy(id, tr("播放缓存不可用，改用分片下载"));
        return;
    }

    // 协调器内部已排队，真正的 start() 会推迟到事件循环；这里同步通知界面，
    // 让同一部影视的播放缓存先撤销，把唯一的网络构建器让给手动下载。
    emit jobsChanged();
}

/// @brief 把 cache-backed 任务退回原有暂存 TS 链路。
/// @note 清空仅属于新链路的缓存路径和状态；media-cache 两轨保留，后续重试
///       仍可重新合成。调用方负责确保构建器/合成器已停止。
void DownloadManager::fallbackCacheBackedToLegacy(const QString &id,
                                                  const QString &message)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return;
    DownloadJob &job = m_jobs[index];
    job.cacheBacked = false;
    job.cachePercent = -1;
    job.cacheVideoPath.clear();
    job.cacheAudioPath.clear();
    job.cacheHasAudio = false;
    if (!job.cacheSubtitlePath.isEmpty())
        QFile::remove(job.cacheSubtitlePath);
    job.cacheSubtitlePath.clear();
    job.cacheSubtitleLanguage.clear();
    job.cacheSubtitleName.clear();
    job.cacheCopySourcePath.clear();
    job.committed = false;
    job.bytesReceived = 0;
    job.bytesTotal = -1;
    job.stagingPath = stagingPathForJob(job, QStringLiteral("ts"));
    job.message = message;
    scheduleSave();
    scheduleNotify();
    QTimer::singleShot(0, this, [this, id] {
        if (!m_shuttingDown)
            startJob(id);
    });
}

/// @brief 用解析前地址还原播放缓存身份。
MediaItem DownloadManager::cacheItemForJob(const DownloadJob &job) const
{
    MediaItem cacheItem = job.item;
    if (job.cacheAliasUrl.isValid() && !job.cacheAliasUrl.isEmpty()) {
        cacheItem.url = job.cacheAliasUrl;
        cacheItem.alternateUrls.clear();
    }
    return cacheItem;
}

/// @brief 校验持久化的两轨路径仍属于本任务的 media-cache 缓存目录。
bool DownloadManager::isValidCacheTrackPath(const DownloadJob &job,
                                            const QString &path, bool video) const
{
    if (path.isEmpty() || !MediaCache::isManagedCachePath(path))
        return false;
    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0)
        return false;

    const QString body = MediaCache::filePathForItem(cacheItemForJob(job));
    if (body.isEmpty())
        return false;
    const QFileInfo bodyInfo(body);
    if (!DownloadPaths::pathsReferToSameFile(info.absolutePath(),
                                             bodyInfo.absolutePath())) {
        return false;
    }
    const QString expectedPrefix =
        bodyInfo.fileName() + (video ? QStringLiteral(".video")
                                     : QStringLiteral(".audio"));
    return info.fileName().startsWith(expectedPrefix, Qt::CaseInsensitive);
}

/// @brief 校验字幕轨路径仍属于本任务缓存目录且名字未被改成其它文件。
bool DownloadManager::isValidCacheSubtitlePath(const DownloadJob &job,
                                               const QString &path) const
{
    if (path.isEmpty() || !MediaCache::isManagedCachePath(path))
        return false;
    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0)
        return false;
    const QString body = MediaCache::filePathForItem(cacheItemForJob(job));
    if (body.isEmpty())
        return false;
    const QFileInfo bodyInfo(body);
    if (!DownloadPaths::pathsReferToSameFile(info.absolutePath(),
                                             bodyInfo.absolutePath())) {
        return false;
    }
    return info.fileName().startsWith(bodyInfo.fileName() + QStringLiteral(".subtitle"),
                                      Qt::CaseInsensitive);
}

/// @brief 校验暂存路径等于本任务计算出的路径，避免状态被改成根外文件。
bool DownloadManager::isValidStagingPath(const DownloadJob &job, const QString &path,
                                         const QString &suffix) const
{
    if (path.isEmpty())
        return false;
    const QString expected = stagingPathForJob(job, suffix);
    return !expected.isEmpty() && DownloadPaths::pathsReferToSameFile(path, expected);
}


/// @brief 两轨缓存完成后直接合成下载 MP4。
/// @note 输出写在暂存区 `.mp4`，成功后由 startStagedCompletion 发布；
///       失败时保留 media-cache 两轨，重试不需要重新下载，但会删掉本次
///       超限/半成品 MP4，避免重试或重启把它当成可发布成品。
bool DownloadManager::startCacheCompose(const QString &id, const QString &videoPath,
                                        const QString &audioPath, bool hasAudio,
                                        const QString &subtitlePath,
                                        const QString &subtitleLanguage,
                                        const QString &subtitleName)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return false;
    DownloadJob &job = m_jobs[index];
    if (m_cacheRemuxes.contains(id))
        return false;
    if (!MediaRemux::isAvailable())
        return false;
    if (!isValidCacheTrackPath(job, videoPath, true))
        return false;
    if (hasAudio && !isValidCacheTrackPath(job, audioPath, false))
        return false;
    // 字幕只做增强：路径不存在/校验失败时丢掉字幕，视频仍按原流程合成。
    QString usableSubtitle = subtitlePath;
    if (!usableSubtitle.isEmpty() && !isValidCacheSubtitlePath(job, usableSubtitle))
        usableSubtitle.clear();

    const QString staging = stagingPathForJob(job, QStringLiteral("mp4"));
    if (staging.isEmpty() || !isValidStagingPath(job, staging, QStringLiteral("mp4")))
        return false;
    // MediaRemux 拒绝覆盖已有目标；重试前先清掉上次的半成品。
    QFile::remove(staging);
    QFile::remove(staging + QStringLiteral(".mvpremux"));
    job.stagingPath = staging;
    job.cacheVideoPath = videoPath;
    job.cacheAudioPath = hasAudio ? audioPath : QString();
    job.cacheHasAudio = hasAudio;
    job.cacheSubtitlePath = usableSubtitle;
    job.cacheSubtitleLanguage = usableSubtitle.isEmpty() ? QString() : subtitleLanguage;
    job.cacheSubtitleName = usableSubtitle.isEmpty() ? QString() : subtitleName;
    job.cacheCopySourcePath.clear();
    job.bytesReceived = 0;
    job.bytesTotal = -1;
    job.committed = false;
    // 合成可能持续很久，不能固定 100%；先按未知进度显示，发布阶段再由
    // 最终文件字节数接管。
    job.cachePercent = -1;
    job.status = DownloadJob::Status::Downloading;
    job.message = tr("正在合成 MP4");
    scheduleSave();
    scheduleNotify();

    MediaRemux *remux = new MediaRemux(this);
    m_cacheRemuxes.insert(id, remux);
    const QPointer<MediaRemux> guard(remux);
    connect(remux, &MediaRemux::finished, this,
            [this, id, guard](bool success, const QString &outputPath,
                              const QString &error) {
                if (guard.isNull() || m_cacheRemuxes.value(id) != guard)
                    return;
                m_cacheRemuxes.remove(id);
                guard->deleteLater();
                const int index = indexOf(id);
                if (index < 0)
                    return;
                DownloadJob &job = m_jobs[index];
                const qint64 limit = effectiveDownloadLimit(job);
                if (!success) {
                    // 字幕转封装失败时先丢字幕重试一次；视频/音频轨道本身没坏，
                    // 不能因为一个字幕流把整条下载任务判死。
                    if (!job.cacheSubtitlePath.isEmpty()) {
                        MVP_LOG_WARNING(lcDownloadManager)
                            << "含字幕合成失败，改为无字幕重试：" << id << error;
                        QFile::remove(job.cacheSubtitlePath);
                        job.cacheSubtitlePath.clear();
                        job.cacheSubtitleLanguage.clear();
                        job.cacheSubtitleName.clear();
                        scheduleSave();
                        if (startCacheCompose(id, job.cacheVideoPath, job.cacheAudioPath,
                                              job.cacheHasAudio, QString(), QString(),
                                              QString()))
                            return;
                    }
                    job.cachePercent = 0;
                    finishJob(id, job.filePath, false,
                              error.isEmpty() ? tr("合成 MP4 失败") : error);
                    return;
                }
                const QFileInfo info(outputPath);
                if (!info.isFile() || info.size() <= 0) {
                    QFile::remove(outputPath);
                    job.cachePercent = 0;
                    job.stagingPath.clear();
                    finishJob(id, job.filePath, false,
                              tr("合成后的 MP4 不存在或为空"));
                    return;
                }
                if (!job.cacheSubtitlePath.isEmpty()) {
                    QFile::remove(job.cacheSubtitlePath);
                    job.cacheSubtitlePath.clear();
                    job.cacheSubtitleLanguage.clear();
                    job.cacheSubtitleName.clear();
                }
                if (info.size() > limit) {
                    // 必须删掉超限暂存，否则失败后点“重试”或崩溃重启时，
                    // startStagedCompletion 只看 .mp4 非空就会再次发布。
                    QFile::remove(outputPath);
                    QFile::remove(outputPath + QStringLiteral(".mvpremux"));
                    job.stagingPath.clear();
                    job.cachePercent = 0;
                    job.bytesReceived = 0;
                    job.bytesTotal = -1;
                    job.committed = false;
                    finishJob(id, job.filePath, false,
                              tr("合成后的 MP4 超过单文件下载上限"));
                    return;
                }
                job.bytesTotal = info.size();
                job.bytesReceived = info.size();
                job.message = tr("正在把 MP4 写入下载目录");
                scheduleSave();
                scheduleNotify();
                startStagedCompletion(id);
            });
    remux->remuxToMp4(videoPath, hasAudio ? audioPath : QString(),
                      usableSubtitle, subtitleLanguage, staging);
    return true;
}

/// @brief 停止两轨合成进程；轨道缓存保持不动。
void DownloadManager::stopCacheCompose(const QString &id)
{
    QPointer<MediaRemux> remux = m_cacheRemuxes.take(id);
    const bool hadCompose = !remux.isNull();
    if (hadCompose) {
        // 断开本管理器的 finished，避免 cancel 后迟到的回调重入任务状态。
        remux->disconnect(this);
        // cancel() 会 kill 并做有限等待，确保旧进程不再占用/清理本次
        // `.mvpremux`；随后本管理器再删除暂存 MP4，避免暂停后继续时把
        // 上一次输出当成品发布。
        remux->cancel();
        remux->deleteLater();
    }
    // 只有真正处于“从两轨合成”阶段才允许清暂存 MP4；普通音乐/直链任务的
    // stagingPath 是整条下载的工作路径，不能在这里被清空。
    if (!hadCompose)
        return;
    const int index = indexOf(id);
    if (index < 0)
        return;
    DownloadJob &job = m_jobs[index];
    job.cachePercent = -1;
    if (job.stagingPath.isEmpty())
        return;
    if (!isValidStagingPath(job, job.stagingPath, QStringLiteral("mp4"))) {
        job.stagingPath.clear();
        return;
    }
    QFile::remove(job.stagingPath);
    QFile::remove(job.stagingPath + QStringLiteral(".mvpremux"));
    job.stagingPath.clear();
}


/// @brief HLS 合并完成后启动 TS→MP4 转封装。
/// @note 暂存任务的转封装也在暂存目录完成，成功后才移入下载目录；失败时
///       仍把有效 TS 发布出去，保持原有“TS 兜底”的用户预期。
void DownloadManager::startRemux(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return;
    DownloadJob &job = m_jobs[index];
    if (m_remuxes.contains(id))
        return;

    const bool staged = !job.stagingPath.isEmpty();
    const QString source = job.workPath();

    if (!MediaRemux::isAvailable()) {
        if (staged) {
            QString published;
            if (publishStagedFile(id, source, &published))
                finishJob(id, published, true,
                          tr("下载完成（TS）：没有找到随程序安装的 FFmpeg"));
            else
                finishJob(id, job.filePath, false,
                          tr("无法把缓存文件写入下载目录"));
        } else {
            finishJob(id, source, true,
                      tr("下载完成（TS）：没有找到随程序安装的 FFmpeg"));
        }
        return;
    }
    // 失败记录重试时源 TS 可能已被用户手动删掉；不再拉起 FFmpeg 空跑，
    // 直接给出可理解的失败原因。
    if (!QFileInfo::exists(source)) {
        finishJob(id, staged ? job.filePath : source, false,
                  tr("无法继续转 MP4：源 TS 文件已不存在"));
        return;
    }

    const QFileInfo tsInfo(source);
    QString output;
    if (staged) {
        output = tsInfo.absolutePath() + QLatin1Char('/')
                 + tsInfo.completeBaseName() + QStringLiteral(".mp4");
        // MediaRemux 拒绝覆盖已有目标；上次退出留下的半成品 .mvpremux
        // 由它自己清，完整 MP4 只会在发布前存在，这里允许重试重新生成。
        QFile::remove(output);
    } else {
        output = reserveFilePath(tsInfo.absolutePath(),
                                 tsInfo.completeBaseName() + QStringLiteral(".mp4"),
                                 job.id);
    }
    if (output.isEmpty()) {
        if (staged) {
            QString published;
            if (publishStagedFile(id, source, &published))
                finishJob(id, published, true,
                          tr("下载完成（TS）：无法分配 MP4 输出文件名"));
            else
                finishJob(id, job.filePath, false,
                          tr("无法把缓存文件写入下载目录"));
        } else {
            finishJob(id, source, true,
                      tr("下载完成（TS）：无法分配 MP4 输出文件名"));
        }
        return;
    }
    // 从失败记录重试时，retryJob 只把状态置为“等待重试”；转码可能持续数分钟，
    // 必须切到“转码中”并落盘通知，否则下载管理器会一直停在等待状态。
    job.status = DownloadJob::Status::Downloading;
    job.message = job.snapshot ? tr("正在合成 MP4（当前分片快照）")
                               : tr("正在合成 MP4");
    scheduleSave();
    scheduleNotify();
    m_remuxOutputs.insert(id, output);
    auto *remux = new MediaRemux(this);
    m_remuxes.insert(id, remux);
    connect(remux, &MediaRemux::finished, this,
            [this, id, remux, output](bool success, const QString &actual,
                                      const QString &error) {
                m_remuxes.remove(id);
                m_remuxOutputs.remove(id);
                remux->deleteLater();
                const int i = indexOf(id);
                if (i < 0 || m_shuttingDown)
                    return;
                DownloadJob &j = m_jobs[i];
                const bool stagedJob = !j.stagingPath.isEmpty();
                if (success && QFileInfo(actual).exists()) {
                    if (stagedJob) {
                        QString published;
                        if (publishStagedFile(id, actual, &published))
                            finishJob(id, published, true, tr("下载完成（MP4）"));
                        else
                            finishJob(id, j.filePath, false,
                                      tr("MP4 已生成，但无法写入下载目录"));
                        return;
                    }
                    // 只有文件仍与下载记录一致时才删除源 TS；用户可能已经把
                    // 同名 TS 换成自己的文件，不能替用户删。
                    if (QFileInfo(j.filePath).size() == j.bytesReceived)
                        QFile::remove(j.filePath);
                    finishJob(id, actual, true, tr("下载完成（MP4）"));
                } else {
                    const QString fallbackMessage =
                        tr("下载完成（TS）：转 MP4 失败%1")
                            .arg(error.isEmpty() ? QString()
                                                 : QStringLiteral("（") + error
                                                       + QStringLiteral("）"));
                    if (stagedJob) {
                        QString published;
                        if (publishStagedFile(id, j.workPath(), &published))
                            finishJob(id, published, true, fallbackMessage);
                        else
                            finishJob(id, j.filePath, false,
                                      tr("转 MP4 失败，且无法把 TS 写入下载目录"));
                        return;
                    }
                    finishJob(id, j.filePath, true, fallbackMessage);
                }
            });
    remux->remuxToMp4(source, output);
}

/// @brief 恢复“暂存区文件已完整、只差转封装或发布”的影视任务。
void DownloadManager::startStagedCompletion(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return;
    DownloadJob &job = m_jobs[index];
    const QString work = job.stagingPath;
    if (work.isEmpty())
        return;

    // 持久化的 stagingPath 也可能被状态文件编辑/旧版本写坏；发布前先确认
    // 它仍是本任务计算出的暂存路径，不能把任意本地文件搬进下载目录。
    if (!isValidStagingPath(job, work,
                            work.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)
                                ? QStringLiteral("mp4")
                                : (job.hls ? QStringLiteral("ts")
                                           : QFileInfo(job.filePath).suffix()))) {
        job.stagingPath.clear();
        finishJob(id, job.filePath, false, tr("暂存路径异常，已停止发布"));
        return;
    }

    if (work.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive)
        && QFileInfo(work).size() > 0) {
        const qint64 limit = effectiveDownloadLimit(job);
        if (QFileInfo(work).size() > limit) {
            // 失败任务点“重试”或崩溃重启后会再次进入这里；超限 MP4 必须
            // 删除并清空暂存，否则会绕过 maxBytes 被当成成品发布。
            QFile::remove(work);
            QFile::remove(work + QStringLiteral(".mvpremux"));
            job.stagingPath.clear();
            job.cachePercent = 0;
            job.bytesReceived = 0;
            job.bytesTotal = -1;
            job.committed = false;
            finishJob(id, job.filePath, false, tr("暂存 MP4 超过单文件下载上限"));
            return;
        }
        QString published;
        if (publishStagedFile(id, work, &published))
            finishJob(id, published, true, tr("下载完成（MP4）"));
        else
            finishJob(id, job.filePath, false, tr("无法把缓存文件写入下载目录"));
        return;
    }

    // 上次转封装可能已经成功，但退出发生在发布前；暂存目录里会有
    // `<base>.mp4`。先发布它，不能重新拉一遍网络。
    const QFileInfo workInfo(work);
    const QString stagedMp4 = workInfo.absolutePath() + QLatin1Char('/')
                              + workInfo.completeBaseName() + QStringLiteral(".mp4");
    if (QFileInfo(stagedMp4).size() > 0) {
        if (QFileInfo(stagedMp4).size() > effectiveDownloadLimit(job)) {
            QFile::remove(stagedMp4);
            QFile::remove(stagedMp4 + QStringLiteral(".mvpremux"));
            job.stagingPath.clear();
            job.cachePercent = 0;
            job.bytesReceived = 0;
            job.bytesTotal = -1;
            job.committed = false;
            finishJob(id, job.filePath, false,
                      tr("暂存 MP4 超过单文件下载上限"));
            return;
        }
        QString published;
        if (publishStagedFile(id, stagedMp4, &published))
            finishJob(id, published, true, tr("下载完成（MP4）"));
        else
            finishJob(id, job.filePath, false, tr("无法把缓存文件写入下载目录"));
        return;
    }

    // 普通直链（音乐/影视）下载到暂存区后不需要转封装，完整即发布。
    if (!job.hls) {
        if (QFileInfo(work).size() > 0) {
            QString published;
            if (publishStagedFile(id, work, &published))
                finishJob(id, published, true, tr("下载完成"));
            else
                finishJob(id, job.filePath, false, tr("无法把下载文件写入下载目录"));
            return;
        }
    } else if (QFileInfo(work).size() > 0) {
        job.status = DownloadJob::Status::Downloading;
        startRemux(id);
        return;
    }

    // 发布已经完成、只是状态没落盘：只有本任务记录过最终文件大小，且
    // 磁盘上的文件与它完全一致时才按完成处理。不能只看“非空文件”，
    // 否则暂存目录被外部清理后，用户同名旧文件会被误认为下载成品。
    const qint64 finalSize = QFileInfo(job.filePath).size();
    if (job.committed && job.bytesReceived > 0 && finalSize == job.bytesReceived) {
        if (finalSize > effectiveDownloadLimit(job)) {
            job.committed = false;
            job.bytesReceived = 0;
            job.bytesTotal = -1;
            finishJob(id, job.filePath, false, tr("最终文件超过单文件下载上限"));
        } else {
            finishJob(id, job.filePath, true, tr("下载完成"));
        }
        return;
    }

    // 暂存文件被外部清理，只能重新下载。清掉旧字节/分片，避免从错误的
    // 分片序号继续。
    job.committed = false;
    job.bytesReceived = 0;
    job.segmentIndex = 0;
    job.segmentCount = 0;
    job.message = tr("缓存暂存文件已不存在，重新下载");
    scheduleSave();
    QTimer::singleShot(0, this, [this, id] {
        const int i = indexOf(id);
        if (i >= 0 && !m_shuttingDown)
            m_jobs[i].status = DownloadJob::Status::Paused;
        pumpQueue();
    });
}

/// @brief 把暂存区里的完整文件移动到下载目录，成功后清理该任务暂存目录。
bool DownloadManager::publishStagedFile(const QString &id, const QString &sourcePath,
                                         QString *publishedPath)
{
    const int index = indexOf(id);
    if (index < 0)
        return false;
    DownloadJob &job = m_jobs[index];
    const QFileInfo sourceInfo(sourcePath);
    if (!sourceInfo.isFile() || sourceInfo.size() <= 0)
        return false;
    if (sourceInfo.size() > effectiveDownloadLimit(job)) {
        // 所有发布路径统一兜底：即使某个恢复分支漏了上限检查，也不能把
        // 超限文件搬进下载目录。属于本任务暂存区的源文件顺手删掉，避免
        // 下一次重试继续命中。
        if (!job.stagingPath.isEmpty()
            && DownloadPaths::pathsReferToSameFile(sourcePath, job.stagingPath)) {
            QFile::remove(sourcePath);
            QFile::remove(sourcePath + QStringLiteral(".mvpremux"));
            job.stagingPath.clear();
        }
        return false;
    }

    const QFileInfo finalInfo(job.filePath);
    if (finalInfo.absolutePath().isEmpty())
        return false;
    QString suffix = sourceInfo.suffix().toLower();
    if (suffix.isEmpty())
        suffix = QStringLiteral("bin");
    const QString desiredName = finalInfo.completeBaseName() + QLatin1Char('.') + suffix;
    QString finalPath = reserveFilePath(finalInfo.absolutePath(), desiredName, id);
    if (finalPath.isEmpty())
        return false;

    QDir().mkpath(QFileInfo(finalPath).absolutePath());
    bool moved = QFile::rename(sourcePath, finalPath);
    if (!moved) {
        // 暂存区在应用数据目录，下载目录可能在另一个盘；跨盘不能 rename，
        // 改为分块复制到下载目录的 .mvpdownload，再原子改名。大文件复制
        // 期间 finishJob 会暂缓收尾，避免界面线程被一次性 QFile::copy 卡住。
        if (startPublishCopy(id, sourcePath, finalPath)) {
            job.filePath = finalPath;
            if (publishedPath != nullptr)
                *publishedPath = finalPath;
            return true;
        }
        return false;
    }
    if (QFileInfo(finalPath).size() != sourceInfo.size()) {
        QFile::remove(finalPath);
        return false;
    }

    job.filePath = finalPath;
    // 记录最终发布的字节数，作为跨启动完成校验的基准。之前 bytesReceived
    // 可能是转封装前的 TS 长度，不能拿来和最终 MP4 比大小。
    job.bytesReceived = QFileInfo(finalPath).size();
    job.bytesTotal = job.bytesReceived;
    job.committed = true;
    const QString stagingDir = sourceInfo.absolutePath();
    if (!stagingDir.isEmpty() && QFileInfo(stagingDir).fileName() == job.id)
        QDir(stagingDir).removeRecursively();
    job.stagingPath.clear();
    if (publishedPath != nullptr)
        *publishedPath = finalPath;
    return true;
}

/// @brief 跨盘发布：把暂存文件分块复制到下载目录的临时文件，完成后改名。
bool DownloadManager::startPublishCopy(const QString &id, const QString &sourcePath,
                                       const QString &finalPath)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return false;
    DownloadJob &job = m_jobs[index];
    const QFileInfo sourceInfo(sourcePath);
    if (!sourceInfo.isFile() || sourceInfo.size() <= 0)
        return false;

    const QString targetPath = finalPath + QStringLiteral(".mvpdownload");
    cancelPublishCopy(id, true);
    QFile *source = new QFile(sourcePath, this);
    QFile *target = new QFile(targetPath, this);
    if (!source->open(QIODevice::ReadOnly)) {
        source->deleteLater();
        target->deleteLater();
        return false;
    }
    QFile::remove(targetPath);
    if (!target->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        source->close();
        source->deleteLater();
        target->deleteLater();
        return false;
    }

    ChunkCopy copy;
    copy.kind = ChunkCopyKind::Publish;
    copy.source = source;
    copy.target = target;
    copy.finalPath = finalPath;
    copy.stagingDir = sourceInfo.absolutePath();
    m_chunkCopies.insert(id, copy);
    job.filePath = finalPath;
    // 暂存源已经完整，剩下的只是写入下载目录。提前标记 committed：
    // 用户在这期间暂停/退出后，下次启动必须重新发布这份已完成的暂存文件，
    // 而不是按 committed=false 重新起一条网络下载（会白拉一遍完整媒体）。
    job.committed = true;
    // 暂存源大小就是发布完成后的最终大小；先写进记录，发布过程中退出时
    // 重启才能用“committed + 字节数”确认下载目录里的文件确实是本任务的。
    job.bytesReceived = sourceInfo.size();
    job.bytesTotal = job.bytesReceived;
    job.status = DownloadJob::Status::Downloading;
    job.message = tr("正在写入下载目录（%1）")
                      .arg(sourceInfo.size() / (1024.0 * 1024.0), 0, 'f', 1);
    scheduleSave();
    scheduleNotify();
    ensureChunkCopyTimer();
    return true;
}

/// @brief 三类后台复制共用的分块搬运循环；每轮每个任务最多 4 MB。
/// @note 完成分支按 kind 分开：种子复制后继续网络下载，完整缓存复制后
///       直接入库/发布，跨盘发布后改名并收尾。失败分支也各自保留原文案。
void DownloadManager::copyChunks()
{
    if (m_shuttingDown) {
        if (m_chunkCopyTimer != nullptr)
            m_chunkCopyTimer->stop();
        return;
    }
    if (m_chunkCopies.isEmpty()) {
        if (m_chunkCopyTimer != nullptr)
            m_chunkCopyTimer->stop();
        return;
    }

    constexpr qint64 kChunk = 4 * 1024 * 1024;

    auto failSeedCopy = [this](const QString &id) {
        const int jobIndex = indexOf(id);
        cancelChunkCopy(id, ChunkCopyKind::Seed, true);
        if (jobIndex >= 0) {
            DownloadJob &job = m_jobs[jobIndex];
            job.seedSourcePath.clear();
            job.seedBytes = 0;
            job.bytesReceived = 0;
            job.segmentIndex = 0;
            job.message = tr("播放缓存复制失败，改为网络下载");
            scheduleSave();
            scheduleNotify();
        }
        QTimer::singleShot(0, this, [this, id] {
            if (!m_shuttingDown)
                startJob(id);
        });
    };

    auto failCacheCopy = [this](const QString &id, const QString &message) {
        const int jobIndex = indexOf(id);
        const QString targetPath = jobIndex >= 0 ? m_jobs.at(jobIndex).filePath : QString();
        cancelChunkCopy(id, ChunkCopyKind::Cache, true);
        if (jobIndex >= 0)
            finishJob(id, targetPath, false, message);
    };

    auto failPublishCopy = [this](const QString &id, const QString &finalPath,
                                  const QString &message) {
        cancelChunkCopy(id, ChunkCopyKind::Publish, true);
        finishJob(id, finalPath, false, message);
    };

    auto finishSeedCopy = [this](const QString &id) {
        const int jobIndex = indexOf(id);
        // 成功结束时保留暂存半成品，只关闭句柄并移除状态。
        cancelChunkCopy(id, ChunkCopyKind::Seed, false);
        if (jobIndex < 0)
            return;
        DownloadJob &job = m_jobs[jobIndex];
        job.bytesReceived = job.seedBytes;
        job.segmentIndex = job.seedSegmentIndex;
        job.hlsFingerprint = job.seedFingerprint;
        job.message = job.hls
            ? tr("已复用播放缓存 %1 个分片，继续网络下载").arg(job.segmentIndex)
            : tr("已复用播放缓存已下载部分，继续网络下载");
        // 种子已落到暂存区，后续重启直接用暂存字节和指纹续传，
        // 不再重复复制。播放缓存正文路径保留到成功后再清理。
        job.seedSourcePath.clear();
        job.seedBytes = 0;
        job.seedSegmentIndex = 0;
        scheduleSave();
        scheduleNotify();
        QTimer::singleShot(0, this, [this, id] {
            if (!m_shuttingDown)
                startJob(id);
        });
    };

    auto finishCacheCopy = [this](const QString &id, QFile *source, QFile *target) {
        const int index = indexOf(id);
        if (index < 0) {
            cancelChunkCopy(id, ChunkCopyKind::Cache, true);
            return;
        }
        DownloadJob &job = m_jobs[index];
        if (!target->flush()) {
            const QString error = target->errorString();
            const QString targetPath = job.filePath;
            cancelChunkCopy(id, ChunkCopyKind::Cache, true);
            finishJob(id, targetPath, false, tr("刷新下载文件失败：%1").arg(error));
            return;
        }
        const QString partial = target->fileName();
        target->close();
        source->close();
        cancelChunkCopy(id, ChunkCopyKind::Cache, false);

        // 复制期间播放缓存可能被播放器/清理逻辑截断或删除。read 到 EOF
        // 只表示“没有更多字节”，不表示源文件还是启动时那么长；不校验
        // 长度会把半截缓存当成完整下载发布出去。
        const qint64 copiedSize = QFileInfo(partial).size();
        if (job.bytesTotal > 0 && copiedSize != job.bytesTotal) {
            QFile::remove(partial);
            finishJob(id, job.filePath, false,
                      tr("播放缓存复制不完整（%1/%2 字节）")
                          .arg(copiedSize)
                          .arg(job.bytesTotal));
            return;
        }

        if (!job.stagingPath.isEmpty()) {
            // 影视 HLS 的完整播放缓存先落到暂存区，再统一发布到下载目录；
            // 中途退出时下载目录里不会出现 .mvpdownload 半成品。
            const QString stagedPath = job.stagingPath;
            // 上一次复制其实已经写完暂存文件，但发布失败/退出被记为失败时，
            // 暂存文件会留在原地。Windows 的 rename 不会覆盖已有目标，直接
            // 重试会一直失败并把刚复制好的 .mvpdownload 删掉；先移除旧的
            // 暂存文件，再接入这次完整复制结果。
            if (QFileInfo::exists(stagedPath) && !QFile::remove(stagedPath)) {
                QFile::remove(partial);
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法替换旧暂存文件"));
                return;
            }
            if (!QFile::rename(partial, stagedPath)) {
                QFile::remove(partial);
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法写入暂存文件"));
                return;
            }
            QString published;
            if (publishStagedFile(id, stagedPath, &published))
                finishJob(id, published, true, tr("下载完成（来自播放缓存）"));
            else
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法写入下载目录"));
            return;
        }

        QString finalPath = job.filePath;
        // 复制期间用户或其他任务可能占用了目标名；先重新分配唯一名，
        // 不能因为一次 rename 冲突就把已经复制好的数据删除。
        if (QFileInfo::exists(finalPath) || isPathReserved(finalPath, job.id)) {
            const QFileInfo info(finalPath);
            const QString reserved =
                reserveFilePath(info.absolutePath(), info.fileName(), job.id);
            if (!reserved.isEmpty())
                finalPath = reserved;
            job.filePath = finalPath;
        }
        if (!QFile::rename(partial, finalPath)) {
            // 可能是路径竞争或权限/磁盘错误。再尝试一次唯一名；仍失败才清理。
            const QFileInfo info(finalPath);
            const QString retryPath =
                reserveFilePath(info.absolutePath(), info.fileName(), job.id);
            if (!retryPath.isEmpty() && retryPath != finalPath
                && QFile::rename(partial, retryPath)) {
                finalPath = retryPath;
                job.filePath = finalPath;
            } else {
                QFile::remove(partial);
                finishJob(id, finalPath, false, tr("缓存复制完成，但无法写入目标文件"));
                return;
            }
        }
        job.filePath = finalPath;
        finishJob(id, finalPath, true, tr("下载完成（来自播放缓存）"));
    };

    auto finishPublishCopy = [this](const QString &id, QFile *source, QFile *target) {
        const auto it = m_chunkCopies.constFind(id);
        if (it == m_chunkCopies.constEnd()
            || it->kind != ChunkCopyKind::Publish) {
            return;
        }
        const QString finalPath = it->finalPath;
        const QString stagingDir = it->stagingDir;
        const QString pendingMessage = it->pendingMessage;
        const QString targetPath = target->fileName();
        const QString sourcePath = source->fileName();
        if (!target->flush()) {
            const QString error = target->errorString();
            cancelChunkCopy(id, ChunkCopyKind::Publish, true);
            finishJob(id, finalPath, false, tr("刷新下载文件失败：%1").arg(error));
            return;
        }
        target->close();
        source->close();
        cancelChunkCopy(id, ChunkCopyKind::Publish, false);

        if (QFileInfo(targetPath).size() != QFileInfo(sourcePath).size()
            || !QFile::rename(targetPath, finalPath)) {
            QFile::remove(targetPath);
            finishJob(id, finalPath, false, tr("无法写入下载目录"));
            return;
        }
        QFile::remove(sourcePath);
        if (!stagingDir.isEmpty())
            QDir(stagingDir).removeRecursively();
        const int index = indexOf(id);
        if (index >= 0) {
            DownloadJob &job = m_jobs[index];
            job.stagingPath.clear();
            job.filePath = finalPath;
        }
        finishJob(id, finalPath, true,
                  pendingMessage.isEmpty() ? tr("下载完成") : pendingMessage);
    };

    const QStringList ids = m_chunkCopies.keys();
    bool changed = false;
    for (const QString &id : ids) {
        auto it = m_chunkCopies.find(id);
        if (it == m_chunkCopies.end())
            continue;
        ChunkCopy &copy = it.value();
        const int index = indexOf(id);
        if (copy.source == nullptr || copy.target == nullptr || index < 0) {
            cancelChunkCopy(id, copy.kind, true);
            continue;
        }

        const qint64 want =
            copy.kind == ChunkCopyKind::Seed ? qMin(kChunk, copy.remaining) : kChunk;
        const QByteArray chunk = copy.source->read(want);
        if (chunk.isEmpty()) {
            const bool sourceError = copy.source->error() != QFileDevice::NoError;
            const bool targetError = copy.target->error() != QFileDevice::NoError;
            if (sourceError || targetError) {
                const QString error = sourceError ? copy.source->errorString()
                                                  : copy.target->errorString();
                if (copy.kind == ChunkCopyKind::Seed) {
                    failSeedCopy(id);
                } else if (copy.kind == ChunkCopyKind::Cache) {
                    failCacheCopy(id, tr("读取播放缓存失败：%1").arg(error));
                } else {
                    failPublishCopy(id, copy.finalPath,
                                    tr("写入下载目录失败：%1").arg(error));
                }
                continue;
            }

            if (copy.kind == ChunkCopyKind::Seed) {
                failSeedCopy(id);
            } else if (copy.kind == ChunkCopyKind::Cache) {
                finishCacheCopy(id, copy.source, copy.target);
                changed = true;
            } else {
                finishPublishCopy(id, copy.source, copy.target);
                changed = true;
            }
            continue;
        }

        if (copy.kind == ChunkCopyKind::Seed && chunk.size() != want) {
            failSeedCopy(id);
            continue;
        }
        if (copy.target->write(chunk) != chunk.size()) {
            const QString error = copy.target->errorString();
            if (copy.kind == ChunkCopyKind::Seed) {
                failSeedCopy(id);
            } else if (copy.kind == ChunkCopyKind::Cache) {
                failCacheCopy(id, tr("写入下载文件失败：%1").arg(error));
            } else {
                failPublishCopy(id, copy.finalPath,
                                tr("写入下载目录失败：%1").arg(error));
            }
            continue;
        }

        if (copy.kind == ChunkCopyKind::Seed) {
            copy.remaining -= chunk.size();
            m_jobs[index].bytesReceived += chunk.size();
            if (copy.remaining <= 0)
                finishSeedCopy(id);
        } else if (copy.kind == ChunkCopyKind::Cache) {
            m_jobs[index].bytesReceived += chunk.size();
            changed = true;
        } else {
            changed = true;
        }
    }
    if (changed) {
        scheduleSave();
        scheduleNotify();
    }
    if (m_chunkCopies.isEmpty() && m_chunkCopyTimer != nullptr)
        m_chunkCopyTimer->stop();
}

/// @brief 共用取消入口；只处理与 kind 匹配的活动复制。
void DownloadManager::cancelChunkCopy(const QString &id, ChunkCopyKind kind,
                                      bool removePartial)
{
    auto it = m_chunkCopies.find(id);
    if (it == m_chunkCopies.end() || it->kind != kind)
        return;

    QFile *source = it->source;
    QFile *target = it->target;
    const QString targetPath = target != nullptr ? target->fileName() : QString();
    QString removePath = targetPath;
    if (kind == ChunkCopyKind::Seed) {
        // 种子复制始终清理暂存半成品，而不是 target 的临时文件名。
        const int index = indexOf(id);
        removePath = index >= 0 ? m_jobs.at(index).partialPath() : QString();
    }
    m_chunkCopies.erase(it);
    if (source != nullptr) {
        source->close();
        source->deleteLater();
    }
    if (target != nullptr) {
        // 种子复制结束前需要把写入页刷到磁盘，避免续传读到短文件。
        if (kind == ChunkCopyKind::Seed)
            target->flush();
        target->close();
        target->deleteLater();
    }
    if (removePartial && !removePath.isEmpty())
        QFile::remove(removePath);
    if (m_chunkCopies.isEmpty() && m_chunkCopyTimer != nullptr)
        m_chunkCopyTimer->stop();
}

void DownloadManager::cancelCacheCopy(const QString &id, bool removePartial)
{
    cancelChunkCopy(id, ChunkCopyKind::Cache, removePartial);
}

/// @brief 停止跨盘发布；removePartial 控制是否删下载目录里的临时副本。
void DownloadManager::cancelPublishCopy(const QString &id, bool removePartial)
{
    cancelChunkCopy(id, ChunkCopyKind::Publish, removePartial);
}

void DownloadManager::ensureChunkCopyTimer()
{
    if (m_chunkCopyTimer != nullptr && !m_chunkCopyTimer->isActive())
        m_chunkCopyTimer->start();
}

/// @brief 把播放缓存前缀分块复制到暂存区半成品，完成后再走网络 DownloadTask。
bool DownloadManager::startSeedCopy(const QString &id)
{
    const int index = indexOf(id);
    if (index < 0 || m_shuttingDown)
        return false;
    DownloadJob &job = m_jobs[index];
    if (job.seedSourcePath.isEmpty() || job.seedBytes <= 0 || job.stagingPath.isEmpty())
        return false;

    QFileInfo sourceInfo(job.seedSourcePath);
    if (!sourceInfo.isFile() || sourceInfo.size() < job.seedBytes)
        return false;
    if (!QDir().mkpath(QFileInfo(job.stagingPath).absolutePath()))
        return false;

    cancelSeedCopy(id, true);
    const QString partial = job.partialPath();
    qint64 offset = QFileInfo(partial).size();
    if (offset > job.seedBytes)
        offset = 0;
    if (offset >= job.seedBytes) {
        // 上次退出/暂停时种子前缀其实已经复制完了，只差切到网络下载。
        // 不能再从头复制一遍几百 MB/几 GB 的播放缓存。
        job.bytesReceived = job.seedBytes;
        job.segmentIndex = job.seedSegmentIndex;
        job.hlsFingerprint = job.seedFingerprint;
        job.seedSourcePath.clear();
        job.seedBytes = 0;
        job.seedSegmentIndex = 0;
        job.message = tr("已复用播放缓存已下载部分，继续网络下载");
        scheduleSave();
        scheduleNotify();
        QTimer::singleShot(0, this, [this, id] {
            if (!m_shuttingDown)
                startJob(id);
        });
        return true;
    }

    QFile *source = new QFile(job.seedSourcePath, this);
    QFile *target = new QFile(partial, this);
    if (!source->open(QIODevice::ReadOnly) || !source->seek(offset)) {
        const QString error = source->errorString();
        source->close();
        source->deleteLater();
        target->deleteLater();
        emit statusMessage(tr("无法读取播放缓存：%1").arg(error));
        return false;
    }
    const QIODevice::OpenMode mode = offset > 0
        ? QIODevice::ReadWrite
        : (QIODevice::WriteOnly | QIODevice::Truncate);
    if (!target->open(mode) || !target->resize(offset) || !target->seek(offset)) {
        const QString error = target->errorString();
        target->close();
        source->close();
        target->deleteLater();
        source->deleteLater();
        emit statusMessage(tr("无法续写下载文件：%1").arg(error));
        return false;
    }

    ChunkCopy copy;
    copy.kind = ChunkCopyKind::Seed;
    copy.source = source;
    copy.target = target;
    copy.remaining = job.seedBytes - offset;
    m_chunkCopies.insert(id, copy);
    job.bytesReceived = offset;
    job.status = DownloadJob::Status::Downloading;
    job.message = job.hls
        ? tr("正在复用播放缓存已完成分片（%1/%2 MB）")
              .arg(offset / (1024.0 * 1024.0), 0, 'f', 1)
              .arg(job.seedBytes / (1024.0 * 1024.0), 0, 'f', 1)
        : tr("正在复用播放缓存已下载部分（%1/%2 MB）")
              .arg(offset / (1024.0 * 1024.0), 0, 'f', 1)
              .arg(job.seedBytes / (1024.0 * 1024.0), 0, 'f', 1);
    scheduleSave();
    scheduleNotify();
    ensureChunkCopyTimer();
    return true;
}

/// @brief 停止种子复制；removePartial 控制是否删除暂存半成品。
void DownloadManager::cancelSeedCopy(const QString &id, bool removePartial)
{
    cancelChunkCopy(id, ChunkCopyKind::Seed, removePartial);
}

/// @brief 把播放缓存拷贝到下载目录，作为已完成文件入库。
/// @return 已开始拷贝返回 true。
bool DownloadManager::startCacheCopy(const QString &id, const QString &sourcePath)
{
    const int index = indexOf(id);
    if (index < 0)
        return false;
    DownloadJob &job = m_jobs[index];

    QFileInfo sourceInfo(sourcePath);
    if (!sourceInfo.isFile() || sourceInfo.size() <= 0) {
        emit statusMessage(tr("播放缓存已不存在：%1").arg(sourcePath));
        return false;
    }
    const qint64 limit = job.maxBytes > 0 ? job.maxBytes : NetLimits::kDownloadBytes;
    if (sourceInfo.size() > limit) {
        emit statusMessage(tr("播放缓存超过单文件下载上限"));
        return false;
    }

    const QString partial = job.partialPath();
    if (!QDir().mkpath(QFileInfo(partial).absolutePath())) {
        emit statusMessage(tr("无法创建下载暂存目录：%1")
                               .arg(QFileInfo(partial).absolutePath()));
        return false;
    }
    qint64 offset = QFileInfo(partial).size();
    if (offset > sourceInfo.size()) {
        // 状态文件里的续传字节不可信时从头复制。
        QFile::remove(partial);
        offset = 0;
    }

    QFile *source = new QFile(sourcePath, this);
    if (!source->open(QIODevice::ReadOnly) || !source->seek(offset)) {
        const QString error = source->errorString();
        source->close();
        source->deleteLater();
        emit statusMessage(tr("无法读取播放缓存：%1").arg(error));
        return false;
    }

    QFile *target = new QFile(partial, this);
    const QIODevice::OpenMode mode = offset > 0
        ? (QIODevice::ReadWrite)
        : (QIODevice::WriteOnly | QIODevice::Truncate);
    if (!target->open(mode) || !target->resize(offset) || !target->seek(offset)) {
        const QString error = target->errorString();
        target->close();
        target->deleteLater();
        source->close();
        source->deleteLater();
        emit statusMessage(tr("无法续写下载文件：%1").arg(error));
        return false;
    }

    job.bytesReceived = offset;
    job.bytesTotal = sourceInfo.size();
    job.status = DownloadJob::Status::Downloading;
    job.message = tr("正在从播放缓存生成下载文件");
    ChunkCopy copy;
    copy.kind = ChunkCopyKind::Cache;
    copy.source = source;
    copy.target = target;
    m_chunkCopies.insert(id, copy);
    ensureChunkCopyTimer();
    return true;
}

/// @brief 任务收尾：更新状态/路径、落盘并通知界面，随后继续排队。
/// @param success 是否成功；失败时保留半成品供重试。
void DownloadManager::finishJob(const QString &id, const QString &path, bool success,
                                const QString &message)
{
    const int index = indexOf(id);
    if (index < 0)
        return;
    DownloadJob &job = m_jobs[index];
    // 跨盘发布还在进行：调用方拿到的只是“发布已开始”，真正完成由
    // copyChunks 的 publish 分支在改名成功后回调本函数。这里暂存收尾消息，
    // 不能提前把任务标成 Completed。
    if (success) {
        auto copyIt = m_chunkCopies.find(id);
        if (copyIt != m_chunkCopies.end()
            && copyIt->kind == ChunkCopyKind::Publish) {
            copyIt->pendingMessage = message;
            scheduleSave();
            scheduleNotify();
            return;
        }
    }
    job.filePath = path;
    const qint64 finalSize = QFileInfo(path).size();
    if (success) {
        job.bytesReceived = finalSize;
        // HLS 任务的记录长度是合并后的 TS，成功转封装后路径已变成 MP4；
        // 完成后统一按最终文件大小收口，否则进度条会停在 TS 大小的比例上。
        job.bytesTotal = job.bytesReceived;
    } else {
        // 失败时 path 通常是最终目标名，真正的半成品在同名 .mvpdownload；
        // 直接按最终路径取大小会把已接收字节清零，丢失续传进度。
        const qint64 partialSize = QFileInfo(path + QStringLiteral(".mvpdownload")).size();
        const qint64 measured = qMax(finalSize, partialSize);
        if (measured > 0)
            job.bytesReceived = measured;
        if (job.bytesTotal <= 0)
            job.bytesTotal = job.bytesReceived;
    }
    job.status = success ? DownloadJob::Status::Completed
                         : DownloadJob::Status::Failed;
    // 先记下缓存源路径：成功分支会清掉 cacheCopySourcePath，但若开启了
    // “下载完成后删除播放缓存”，还需要这个精确路径做清理。新建的
    // cache-backed 任务没有 cacheCopySourcePath/seed，必须从两轨路径反推
    // 条目正文目录；否则 cacheAliasUrl 与 job.item 身份不一致时，
    // removeForItem 找不到实际目录，默认清理会留下两轨。
    const QString copiedCachePath = job.cacheCopySourcePath;
    QString cleanupSource = !copiedCachePath.isEmpty()
        ? copiedCachePath
        : job.seedCacheBodyPath;
    if (cleanupSource.isEmpty())
        cleanupSource = cacheBodyFromTrackPath(job.cacheVideoPath);
    if (cleanupSource.isEmpty())
        cleanupSource = cacheBodyFromTrackPath(job.cacheAudioPath);
    if (!cleanupSource.isEmpty() && !MediaCache::isManagedCachePath(cleanupSource))
        cleanupSource.clear();
    if (success) {
        job.committed = true;
        job.pausedByUser = false;
        job.cacheCopySourcePath.clear();
        job.seedSourcePath.clear();
        job.seedBytes = 0;
        job.seedSegmentIndex = 0;
        job.seedFingerprint.clear();
        if (AppSettings::removePlaybackCacheAfterDownload()) {
            // 不能只在 cleanupSource 非空时安排清理：直接网络下载没有复用
            // 播放缓存，但播放器可能已经留下完整/半成品缓存。成功下载后
            // 统一按条目身份清理播放缓存与歌词缓存。
            job.cleanupMediaAndLyrics = true;
            if (!cleanupSource.isEmpty())
                job.cleanupCachePath = cleanupSource;
        }
        job.seedCacheBodyPath.clear();
        // 两轨已在成功后删除/安排删除，完成记录不能再指向已不存在的缓存。
        job.cacheVideoPath.clear();
        job.cacheAudioPath.clear();
        job.cacheHasAudio = false;
    } else {
        // 合成/缓存失败后不能继续显示 100%；失败行应回到可重试的进度。
        if (job.cacheBacked && job.cachePercent >= 100)
            job.cachePercent = 0;
    }
    QString finalMessage = message;
    if (success && job.snapshot && !finalMessage.contains(QStringLiteral("快照"))) {
        // 不把无 ENDLIST 的结果伪装成“完整下载”；下载管理器与状态栏都显示快照提示。
        finalMessage += tr("（当前分片快照，可能不完整）");
    }
    job.message = finalMessage;
    job.completedAt = QDateTime::currentDateTime();
    // 先复制信号参数，不能在 emit 后再访问 job：槽函数可能同步 removeJob()。
    const MediaItem completedItem = job.item;
    scheduleSave();
    scheduleNotify();

    if (success) {
        // 命中缓存复制时，下载文件已经完整落盘；此时删除播放缓存不会影响
        // 下载结果。若播放器仍占用缓存，cleanupPendingCaches 会失败并定时
        // 重试，剩余路径写进 downloads.json，下次启动继续清理。
        if (!cleanupSource.isEmpty() || job.cleanupMediaAndLyrics)
            cleanupPendingCaches();
        emit statusMessage(finalMessage);
        emit jobCompleted(completedItem, path);
    }
    // finishJob 可能在 startRemux/pumpQueue 栈内被调用；同步 pump 会让
    // 大量 Paused HLS 任务递归 startJob -> finishJob，改为事件循环排队。
    QTimer::singleShot(0, this, &DownloadManager::pumpQueue);
}
