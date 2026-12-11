#ifndef DOWNLOADMANAGER_H
#define DOWNLOADMANAGER_H

#include "download/DownloadJob.h"
#include "download/DownloadRateLimiter.h"
#include "util/TransferRate.h"

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QVector>
#include <QUrl>

#include <functional>

class DownloadTask;
class HlsCacheBuilder;
class HttpClient;
class MediaRemux;
class QFile;
class QTimer;

/// 下载队列与持久化：
/// - 任务状态写 Data/downloads.json，退出后保留临时文件并在下次启动时自动续传；
/// - 所有任务完成后，如果是视频且列表里存在同一来源，发出 jobCompleted 供播放列表改成本地路径；
/// - HLS 影视优先让 HlsCacheBuilder 只缓存两轨，再直接合成 MP4；没有 FFmpeg
///   或快照任务回退到“合并 TS 再无损转 MP4”的旧链路。
class DownloadManager : public QObject
{
    Q_OBJECT

public:
    explicit DownloadManager(HttpClient *http, QObject *parent = nullptr);
    ~DownloadManager() override;

    /// 把真实 HLS 分片地址换成本机流转代理地址；空返回值表示本次回退直连。
    /// 与 HlsCacheBuilder 共用同一签名和同一缓存 identity，手动下载才能命中
    /// 播放预取/整段缓存已经拉过的分片，而不是再回源一份。
    using HlsProxyUrlResolver = std::function<QUrl(
        const QUrl &url, const QHash<QString, QString> &headers,
        const QString &cachePath, const QString &cacheIdentity,
        const QUrl &sourceOrigin)>;
    void setHlsProxyUrlResolver(HlsProxyUrlResolver resolver);

    /// 从播放缓存复用的 HLS 已完成分片。下载任务会先把这段前缀复制到暂存区，
    /// 再用 fingerprint 校验播放列表；不一致时 DownloadTask 会丢弃并从头下载。
    struct CacheSeed
    {
        QString sourcePath;
        qint64 bytes = 0;
        int segmentIndex = 0;
        QString fingerprint;
        QString cacheBodyPath;
    };

    QString enqueue(const MediaItem &item, const QUrl &url,
                    const QHash<QString, QString> &headers,
                    const QString &filePath, bool hls, qint64 maxBytes,
                    QString *queuedPath = nullptr, bool *alreadyQueued = nullptr,
                    const CacheSeed *seed = nullptr,
                    const QUrl &preResolutionUrl = QUrl());
    /// 命中完整播放缓存时，从无后缀缓存异步复制出带正确后缀的下载文件。
    /// 不占用下载并发槽位，但同样走 `.mvpdownload` 临时文件与完成信号。
    /// @param stageInDownloadCache true 时先写 download-cache 再发布；
    ///        false 时直接写下载目录的 `.mvpdownload` 后改名，避免大文件在
    ///        download-cache 里再存一份完整正文副本。
    QString importFromCache(const MediaItem &item, const QString &cachePath,
                            const QString &filePath, qint64 maxBytes = 0,
                            QString *queuedPath = nullptr,
                            bool *alreadyQueued = nullptr,
                            bool stageInDownloadCache = true);
    /// 在下载队列范围内分配不冲突的目标名；先由界面调用显示文件名，
    /// enqueue 内部还会再校验一次，避免调用方绕过队列。
    QString reserveFilePath(const QString &directory, const QString &fileName) const;
    const QVector<DownloadJob> &jobs() const { return m_jobs; }

    int activeCount() const;
    /// 设置同时下载上限；范围 1..10，已在运行的任务不会被打断，
    /// 调高后立即补拉排队任务，调低后等活跃数自然回落。
    void setMaxConcurrentDownloads(int max);

    /// 全局下载限速（字节/秒）；0 表示不限速。所有 DownloadTask 共用。
    void setSpeedLimitBytesPerSecond(qint64 bytesPerSecond);
    qint64 speedLimitBytesPerSecond() const { return m_rateLimiter.bytesPerSecond(); }
    /// 按 id 把队列任务移动到 beforeId 之前；beforeId 为空时放到未完成队列末尾。
    /// 只调整排队顺序，不打断正在下载的任务。
    bool moveJobs(const QStringList &ids, const QString &beforeId);
    /// 批量暂停/继续/移除；返回实际生效数量。
    int pauseJobs(const QStringList &ids);
    int resumeJobs(const QStringList &ids);
    int removeJobs(const QStringList &ids);
    bool isEmpty() const { return m_jobs.isEmpty(); }

    void resumePending();
    void shutdownForExit();

    bool removeJob(const QString &id);
    /// 该任务的播放缓存是否正在后台清理：为真时记录会保留到清理成功，
    /// 界面据此显示“清理中”，避免用户点了移除却看不到任何变化。
    bool isCacheCleanupPending(const QString &id) const;
    /// 正在后台清理缓存的任务数，用于列表汇总文案。
    int cacheCleanupPendingCount() const;
    /// 暂停正在下载/转封装/暂存复制的任务，或冻结排队中的任务；两者都保留
    /// 已下载进度，之后可继续。排队任务不会在并发槽位空出后自动开始。
    bool pauseJob(const QString &id);
    /// 继续已暂停任务；不重置续传字节。
    bool resumeJob(const QString &id);
    /// allowIncomplete=true 是用户确认后的“按当前分片强制下载”，
    /// 仅对缺少 #EXT-X-ENDLIST 且未声明 VOD 的失败任务生效。
    bool retryJob(const QString &id, bool allowIncomplete = false);
    void clearCompleted();

signals:
    void jobsChanged();
    void jobCompleted(const MediaItem &item, const QString &localPath);
    void statusMessage(const QString &message);

private:
    /// 三类后台搬运共用一套状态：播放缓存复制、种子前缀复制、跨盘发布。
    enum class ChunkCopyKind {
        Cache,   ///< 播放缓存整文件复制到下载暂存区
        Seed,    ///< 播放缓存前缀复制到下载暂存区
        Publish  ///< 暂存文件跨盘复制到下载目录
    };

    struct ChunkCopy
    {
        ChunkCopyKind kind = ChunkCopyKind::Cache;
        QFile *source = nullptr;
        QFile *target = nullptr;
        /// Seed 需要精确搬完的字节数；Cache/Publish 读到 EOF 为止。
        qint64 remaining = -1;
        QString finalPath;      ///< Publish 的最终目标
        QString stagingDir;     ///< Publish 完成后可删除的暂存目录
        QString pendingMessage; ///< Publish 期间 finishJob 暂存的收尾文案
    };
    int indexOf(const QString &id) const;
    QString reserveFilePath(const QString &directory, const QString &fileName,
                            const QString &ignoreId) const;
    bool isPathReserved(const QString &path, const QString &ignoreId) const;
    bool isPathOwnedByAnyJob(const QString &path) const;
    void load();
    void saveNow();
    void scheduleSave();
    void scheduleNotify();
    /// 每 500ms 检查一次任务速度，并用相邻真实字节采样更新单任务速度；
    /// 速度只是运行时数据，不进入持久化状态文件。
    void sampleTransferSpeeds();
    /// 用一次真实字节采样更新任务速度；返回速度是否变化。
    bool noteTransferSample(DownloadJob &job, qint64 bytes, qint64 nowMs);
    void scheduleRemoveFile(const QString &path, int attempt = 0);
    /// 清理单条下载记录挂着的播放缓存/歌词缓存；返回 false 表示仍有缓存
    /// 被占用（或已交给后台线程正在删），需要保留记录并定时重试。
    bool cleanupJobCaches(DownloadJob &job, bool *changed = nullptr);
    /// 后台缓存删除的回报：清掉对应任务的清理标记，必要时补删记录。
    void onCacheRemovalFinished(const QString &requestId, bool ok, const QString &detail);
    /// 清理所有已完成记录挂着的缓存；被播放器占用时定时重试，程序重启后
    /// 也会继续。只删应用自己的播放/歌词缓存，不碰用户下载文件。
    void cleanupPendingCaches();
    /// 状态文件超限时是否可以安全丢弃这条记录。
    /// @note 带暂存/半成品/提交文件或缓存清理标记的记录不能丢，否则
    ///       对应文件会失去唯一管理入口。
    bool canTrimForStateLimit(const DownloadJob &job) const;
    /// 升级迁移：把旧版本放在下载目录 `.download-cache` 里的暂存文件搬到
    /// 应用数据目录，避免重启后继续在下载目录重建缓存；搬不到时保留原
    /// 路径，宁可暂时留旧缓存也不能丢续传进度。
    void migrateLegacyStagingPaths();
    /// 校验暂存文件是否还在；被用户手动清理时同步清零续传点和分片进度，
    /// 避免界面显示“59/649 分片、0%”这种前后不一致的状态。
    void reconcileStagingState();
    /// 迁移遗留：旧版本把暂存分片放在下载目录下的 `.download-cache`，
    /// 新版本统一放到应用数据目录；启动时清掉旧目录，避免用户误以为
    /// 下载目录里还在持续产生缓存。
    void cleanLegacyDownloadCaches();
    void pumpQueue();
    void startJob(const QString &id);
    /// cache-backed HLS 下载：先让 HlsCacheBuilder 在 media-cache 完成双轨
    /// 下载，再从两轨直接合成最终 MP4 发布。
    void startCacheBackedJob(const QString &id);
    /// 停止 cache-backed 构建器并保留轨道续传现场；暂停/退出/删除共用。
    void stopCacheBuilder(const QString &id);
    /// 把 cache-backed 任务退回原有 TS 暂存链路；没有 FFmpeg、快照列表或
    /// 构建器无法启动时使用。
    void fallbackCacheBackedToLegacy(const QString &id, const QString &message);
    /// 用解析前地址还原播放缓存身份，和 HlsCacheBuilder 创建缓存目录时一致。
    MediaItem cacheItemForJob(const DownloadJob &job) const;
    /// 缓存内的轨道/字幕路径必须位于 media-cache、属于本任务的缓存目录，
    /// 且文件名以 `<正文名><suffix>` 开头；三轨共用一套校验，避免状态文件
    /// 被篡改后拿根外文件合成。
    bool isValidCacheArtifactPath(const DownloadJob &job, const QString &path,
                                  const QString &suffix) const;
    /// 暂存路径必须等于 stagingPathForJob 计算出的本任务路径。
    bool isValidStagingPath(const DownloadJob &job, const QString &path,
                            const QString &suffix) const;
    /// 两轨缓存完成后直接合成最终 MP4；输出先落暂存区，再原子发布。
    bool startCacheCompose(const QString &id, const QString &videoPath,
                           const QString &audioPath, bool hasAudio,
                           const QString &subtitlePath,
                           const QString &subtitleLanguage,
                           const QString &subtitleName);
    void stopCacheCompose(const QString &id);
    bool startCacheCopy(const QString &id, const QString &sourcePath);
    void startRemux(const QString &id);
    /// 三套复制共用的分块搬运循环，按 kind 走各自的完成/失败分支。
    void copyChunks();
    void cancelCacheCopy(const QString &id, bool removePartial);
    /// 下载任务统一暂存路径；HLS 默认用 `ts`，音乐直链用最终后缀。
    QString stagingPathForJob(const DownloadJob &job,
                              const QString &suffix = QStringLiteral("ts")) const;
    /// 下载开始前把播放缓存前缀分块复制到暂存区，避免大文件阻塞 UI。
    bool startSeedCopy(const QString &id);
    void cancelSeedCopy(const QString &id, bool removePartial);
    /// 暂存文件发布到下载目录：同盘直接 rename；跨盘时启动分块复制，
    /// 复制期间 finishJob 会暂缓收尾，避免大文件拷贝卡住界面。
    bool publishStagedFile(const QString &id, const QString &sourcePath,
                           QString *publishedPath);
    /// 恢复“已提交成品”：记录字节数与磁盘一致才认完成，超限则清零重下。
    /// 返回 true 表示本函数已收尾（完成或判失败），调用方应立即返回。
    bool recoverCommittedFinalFile(const QString &id);
    /// 发布暂存文件并收尾：成功按 okMessage 记完成，失败按 failMessage 记失败。
    bool publishAndFinish(const QString &id, const QString &sourcePath,
                          const QString &okMessage, const QString &failMessage);
    /// 删除超限暂存 MP4、清空暂存与进度，并按 message 记失败。
    void discardOversizedStagedMp4(const QString &id, const QString &path,
                                   const QString &message);
    bool startPublishCopy(const QString &id, const QString &sourcePath,
                          const QString &finalPath);
    void cancelPublishCopy(const QString &id, bool removePartial);
    /// 共用取消入口；只处理与 kind 匹配的活动复制，避免误停同任务另一阶段。
    void cancelChunkCopy(const QString &id, ChunkCopyKind kind, bool removePartial);
    /// 启动共用计时器；已在运行时不重复 start。
    void ensureChunkCopyTimer();
    /// 上次退出时暂存区可能已有完整 TS 或 MP4，恢复时应先转封装/发布而不是重下。
    void startStagedCompletion(const QString &id);
    void finishJob(const QString &id, const QString &path, bool success,
                   const QString &message);

    HttpClient *m_http = nullptr;
    HlsProxyUrlResolver m_hlsProxyUrlResolver;
    QVector<DownloadJob> m_jobs;
    QHash<QString, QPointer<DownloadTask>> m_tasks;
    /// 每个 cache-backed 下载任务独立持有一个构建器；并发上限由
    /// pumpQueue()/m_maxConcurrentDownloads 统一控制。播放缓存由
    /// HlsCacheCoordinator 单独服务，二者不再共用一个串行构建器。
    QHash<QString, QPointer<HlsCacheBuilder>> m_hlsBuilders;
    QHash<QString, QPointer<MediaRemux>> m_cacheRemuxes;
    QHash<QString, MediaRemux *> m_remuxes;
    QHash<QString, QString> m_remuxOutputs;
    QHash<QString, ChunkCopy> m_chunkCopies;
    QTimer *m_saveTimer = nullptr;
    QTimer *m_notifyTimer = nullptr;
    QTimer *m_speedTimer = nullptr;
    /// 单任务速度采样状态；复用统一的速度平滑算法，更新下载也使用同一实现。
    QHash<QString, TransferRate> m_speedStates;
    QTimer *m_chunkCopyTimer = nullptr;
    QTimer *m_cacheCleanupTimer = nullptr;
    /// 已交给后台线程、还没回报结果的缓存清理请求（按任务 id 记）。
    /// @note 后台请求自己会重试一轮，这里再去重投递，避免定时器每跳一次
    ///       就往工作线程塞一份同样的删除任务。
    QSet<QString> m_cacheCleanupInFlight;
    /// 用户要求删除记录、但缓存清理还在后台跑的任务。清理成功后记录才真正移除，
    /// 清理失败则保留记录交给定时器重试，缓存不会失去管理入口。
    QSet<QString> m_deleteAfterCleanup;
    DownloadRateLimiter m_rateLimiter;
    QString m_statePath;
    /// 同时下载路数；默认保持旧的 2 路，启动后由下载控制器按设置覆盖。
    int m_maxConcurrentDownloads = 2;
    bool m_shuttingDown = false;
    /// 状态文件超过上限且无法安全裁剪时只提示一次，避免每次自动保存都刷状态栏。
    bool m_stateLimitWarned = false;
};

#endif // DOWNLOADMANAGER_H
