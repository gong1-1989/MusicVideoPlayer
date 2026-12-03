/// @file DownloadController.cpp
/// @brief 下载入口的目录选择、缓存复用与队列桥接实现。
#include "ui/DownloadController.h"

#include "cache/HlsCacheCoordinator.h"
#include "cache/MediaCache.h"
#include "download/DownloadConcurrency.h"
#include "download/DownloadManager.h"
#include "download/DownloadPaths.h"
#include "download/DownloadTask.h"
#include "lyrics/LyricsDownloader.h"
#include "settings/AppSettings.h"
#include "ui/DownloadManagerDialog.h"
#include "util/Logging.h"
#include "util/NetworkAddressPolicy.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QNetworkInformation>
#include <QSaveFile>
#include <QUrl>

#include <utility>

Q_LOGGING_CATEGORY(lcDownloadController, "mvp.ui.download")

/// @brief 构造下载控制器并创建内部 DownloadManager。
/// @param http 共享 HTTP 客户端。
/// @param dialogParent 下载管理器对话框的父窗口，可为空。
/// @param parent 父对象。
/// @param hlsCoordinator 主窗口共享的 HLS 缓存协调器；为空时自建，保证独立
///        使用本控制器的测试也有一个串行调度器。
DownloadController::DownloadController(HttpClient *http, QWidget *dialogParent,
                                       QObject *parent,
                                       HlsCacheCoordinator *hlsCoordinator)
    : QObject(parent)
    , m_http(http)
    , m_dialogParent(dialogParent)
    , m_hlsCoordinator(hlsCoordinator)
    , m_manager(nullptr)
{
    if (m_hlsCoordinator == nullptr)
        m_hlsCoordinator = new HlsCacheCoordinator(http, this);
    m_manager = new DownloadManager(http, this, m_hlsCoordinator);
    MVP_LOG_INFO(lcDownloadController) << "初始化下载控制器";
    connect(m_manager, &DownloadManager::statusMessage,
            this, &DownloadController::statusMessage);
    // 下载管理器可能还没打开；先把最新提示缓存下来，打开窗口时补显示。
    connect(this, &DownloadController::statusMessage, this,
            [this](const QString &message) {
                m_lastStatus = message;
                if (m_dialog != nullptr)
                    m_dialog->setStatusMessage(message);
            });
    connect(m_manager, &DownloadManager::jobCompleted,
            this, [this](const MediaItem &item, const QString &localPath) {
                MVP_LOG_INFO(lcDownloadController) << "下载任务完成，交给媒体库"
                                                   << item.displayName() << localPath;
                emit itemDownloaded(item, localPath);
                // 音频落盘成功后再抓歌词。两条下载收尾路径（网络下载和缓存
                // 导入）最终都会发 jobCompleted，因此这里只需接一次。
                if (m_lyricsDownloader != nullptr)
                    m_lyricsDownloader->enqueue(item, localPath);
            });
    // 只转发“队列变了”这件事。界面层不需要拿到 DownloadManager，也能在
    // 任务启动/完成时暂停或恢复同一条目的后台整段缓存。
    connect(m_manager, &DownloadManager::jobsChanged,
            this, &DownloadController::downloadQueueChanged);

    m_lyricsDownloader = new LyricsDownloader(http, this);
    connect(m_lyricsDownloader, &LyricsDownloader::lyricsFetched,
            this, &DownloadController::saveLyrics);
    connect(m_lyricsDownloader, &LyricsDownloader::lyricsFailed,
            this, &DownloadController::reportLyricsFailure);

    applyDownloadConcurrency();
    // 智能推荐依赖当前网络类型：切到蜂窝/计费网络时立即收紧，恢复 Wi-Fi/
    // 有线后再按 CPU 和网络重新放开。固定路数不受网络变化影响。
    QNetworkInformation::loadDefaultBackend();
    if (QNetworkInformation *network = QNetworkInformation::instance()) {
        const auto refresh = [this] {
            if (DownloadConcurrency::isSmart(AppSettings::downloadConcurrency()))
                applyDownloadConcurrency();
        };
        connect(network, &QNetworkInformation::transportMediumChanged, this, refresh);
        connect(network, &QNetworkInformation::reachabilityChanged, this, refresh);
    }
}

DownloadController::~DownloadController()
{
    // DownloadManager 析构会遍历自己的 HLS 请求并调用协调器撤销；协调器
    // 是本控制器的 QObject 子对象，默认子对象销毁顺序可能先删协调器，
    // 因此这里显式先删管理器，确保撤销调用落在仍存活的协调器上。
    delete m_manager;
    m_manager = nullptr;
}

/// @brief 把设置里的并发模式解析成实际路数并交给下载管理器。
void DownloadController::applyDownloadConcurrency()
{
    if (m_manager == nullptr)
        return;
    const int mode = AppSettings::downloadConcurrency();
    const int resolved = DownloadConcurrency::resolve(mode);
    MVP_LOG_INFO(lcDownloadController) << "应用下载并发模式" << mode << resolved;
    m_manager->setMaxConcurrentDownloads(resolved);
}

/// @brief 把设置里的全局下载限速应用到下载管理器。
/// @note 设置页保存后由主窗口调用；运行中的任务只更新共享令牌桶，不重建任务。
void DownloadController::applyDownloadSpeedLimit()
{
    if (m_manager == nullptr)
        return;
    const int limitKBps = AppSettings::downloadSpeedLimitKBps();
    MVP_LOG_INFO(lcDownloadController) << "应用全局下载限速" << limitKBps << "KB/s";
    m_manager->setSpeedLimitBytesPerSecond(qint64(limitKBps) * 1024);
}

/// @brief 设置条目补全回调（通常注入 SourceRegistry::mediaItemWithCredentials）。
void DownloadController::setMediaItemResolver(std::function<MediaItem(const MediaItem &)> resolver)
{
    m_itemResolver = std::move(resolver);
}

/// @brief 设置“当前实际播放线路”查询回调，用于下载跟随备用线路。
void DownloadController::setActiveSourceResolver(std::function<QUrl(const MediaItem &)> resolver)
{
    m_activeSourceResolver = std::move(resolver);
}

/// @brief 把手动 HLS 下载的分片请求接入播放器流转代理。
/// @note 只在播放代理已就绪时由主窗口注入；返回空地址时 DownloadTask 自动直连。
void DownloadController::setHlsProxyUrlResolver(
    std::function<QUrl(const QUrl &, const QHash<QString, QString> &,
                       const QString &, const QString &, const QUrl &)> resolver)
{
    if (m_manager != nullptr)
        m_manager->setHlsProxyUrlResolver(std::move(resolver));
}

/// @brief 把单条在线条目加入下载队列。
/// @param item 已解析出真实媒体地址的条目。
/// @param preResolutionUrl 网页播放页解析前的原始地址，用于命中完整播放缓存。
void DownloadController::download(const MediaItem &item,
                                  const QUrl &preResolutionUrl)
{
    downloadToDirectory(item, QString(), preResolutionUrl);
}

/// @brief 把合集里的一集加入下载队列，并落到合集同名子目录。
/// @param item 用户请求下载的条目。
/// @param collectionFolder 整组下载时由窗口统一算出的合集目录名；单条入口
///        不会走这里，避免用户单独下载某一集时也被放进合集目录。
/// @param preResolutionUrl 网页播放页解析前的原始地址，用于命中播放缓存。
void DownloadController::downloadInCollection(const MediaItem &item,
                                               const QString &collectionFolder,
                                               const QUrl &preResolutionUrl)
{
    const QString folder = collectionFolder.trimmed().isEmpty()
        ? DownloadPaths::collectionFolderName(item.collectionTitle, item.title)
        : collectionFolder;
    downloadToDirectory(item, folder, preResolutionUrl);
}

/// @brief 下载公共实现：解析地址、选择目录、复用播放缓存并入队。
/// @param item 用户请求下载的条目。
/// @param collectionFolder 合集目录名；空表示直接放在媒体类型根目录。
/// @param preResolutionUrl 网页播放页解析前的原始地址，用于命中播放缓存。
/// @note 只接受 http/https 直链；下载目录按音乐/影视拆分，合集再按剧名/
///       专辑名建子目录；文件名走唯一化，队列提示用 enqueue 返回的实际路径，
///       避免提示预分配但未使用的名字。
void DownloadController::downloadToDirectory(const MediaItem &item,
                                             const QString &collectionFolder,
                                             const QUrl &preResolutionUrl)
{
    MVP_LOG_INFO(lcDownloadController) << "用户请求下载" << item.displayName()
                                       << (item.type == MediaType::Video ? QStringLiteral("影视")
                                                                         : QStringLiteral("音乐"));
    const MediaItem resolved = m_itemResolver ? m_itemResolver(item) : item;
    if (!resolved.online) {
        MVP_LOG_WARNING(lcDownloadController) << "本地文件无需下载" << resolved.displayName();
        emit statusMessage(tr("本地文件无需下载"));
        return;
    }

    // 当前正在播放的同一条目可能已经从主线路切到备用线路；下载必须跟随
    // 实际可用地址，否则会重新请求主线路的分享页/403 地址。
    const QUrl activeSource =
        m_activeSourceResolver ? m_activeSourceResolver(resolved) : QUrl();
    const QUrl source =
        activeSource.isValid() && !activeSource.isEmpty()
            && NetworkAddressPolicy::isHttpMediaUrl(activeSource)
            ? activeSource
            : preferredPlaybackUrl(resolved);
    if (!NetworkAddressPolicy::isHttpMediaUrl(source)) {
        MVP_LOG_WARNING(lcDownloadController) << "条目没有可下载的 HTTP 直链"
                                               << resolved.displayName();
        emit statusMessage(tr("该条目没有可下载的直链地址"));
        return;
    }

    // 下载根目录由设置决定，其下再按媒体类型分“音乐”“影视”子目录；
    // 整组下载时再在媒体类型目录下按合集名建子目录，让同一部剧/同一张专辑
    // 的每一集集中在一个文件夹里。队列里的目标路径仍由唯一文件名生成，
    // 避免同名覆盖。
    const QString root = AppSettings::downloadDir();
    const QString mediaDirectory =
        DownloadPaths::mediaDirectory(root, resolved.type == MediaType::Video);
    const QString directory = collectionFolder.trimmed().isEmpty()
        ? mediaDirectory
        : DownloadPaths::collectionDirectory(root,
                                             resolved.type == MediaType::Video,
                                             collectionFolder);
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        const QString message = tr("无法创建下载目录：%1").arg(directory);
        MVP_LOG_WARNING(lcDownloadController) << message;
        emit statusMessage(message);
        if (m_dialogParent != nullptr)
            QMessageBox::warning(m_dialogParent, tr("无法下载"), message);
        return;
    }

    const bool hls = DownloadTask::looksLikeHls(source);
    const bool hlsVideo = hls && resolved.type == MediaType::Video;
    const QString suffix = hls
        ? QStringLiteral(".mp4")
        : DownloadPaths::suffixForDownload(source, hls,
                                           resolved.type == MediaType::Video);
    QString fileName = resolved.title.trimmed();
    if (fileName.isEmpty())
        fileName = tr("未命名");
    fileName = DownloadTask::sanitizeFileName(fileName, suffix);
    const QString target = m_manager->reserveFilePath(directory, fileName);
    if (target.isEmpty()) {
        const QString message = tr("无法为下载分配唯一文件名：%1").arg(directory);
        MVP_LOG_WARNING(lcDownloadController) << message;
        emit statusMessage(message);
        if (m_dialogParent != nullptr)
            QMessageBox::warning(m_dialogParent, tr("无法下载"), message);
        return;
    }
    const qint64 limit = qint64(AppSettings::downloadLimitMb()) * 1024 * 1024;

    // 播放缓存是给播放器用的无后缀副本；下载是用户要长期保存的文件。
    // 下载前先看这条目是否已有完整缓存：有就直接异步复制成带正确后缀的
    // 下载文件，既省一次网络下载，也保留用户可识别的文件名。
    const QString cached = MediaCache::completeFileForItem(resolved, preResolutionUrl);
    if (!cached.isEmpty()) {
        MVP_LOG_INFO(lcDownloadController) << "发现完整播放缓存，转为本地复制" << cached;
        QString queuedPath;
        bool alreadyQueued = false;
        // HLS 影视已经完整缓存时直接写最终目录的 `.mvpdownload`，不再经
        // download-cache 复制一份完整正文；复制完成后原子改名。直链音乐/
        // 影视仍走应用暂存区，保持既有发布与续传行为。
        const QString copyId = m_manager->importFromCache(
            resolved, cached, target, limit, &queuedPath, &alreadyQueued, !hlsVideo);
        if (alreadyQueued) {
            MVP_LOG_INFO(lcDownloadController) << "条目已在下载队列中，忽略重复请求"
                                               << resolved.displayName();
            return;
        }
        if (!copyId.isEmpty()) {
            if (queuedPath.isEmpty())
                queuedPath = target;
            MVP_LOG_INFO(lcDownloadController) << "已从播放缓存生成下载" << queuedPath;
            emit statusMessage(tr("已从播放缓存生成下载：%1")
                                   .arg(QFileInfo(queuedPath).fileName()));
            return;
        }
        // 缓存读取失败时退回普通网络下载，不让下载入口因此失效。
        MVP_LOG_WARNING(lcDownloadController) << "播放缓存复制任务未创建，回退网络下载" << cached;
    }

    QString queuedPath;
    bool alreadyQueued = false;
    DownloadManager::CacheSeed seed;
    bool hasSeed = false;
    if (hlsVideo) {
        // 半成品播放缓存按“已完成分片前缀”复用：先复制到下载暂存区，
        // 由 DownloadTask 重新解析播放列表并用指纹校验；不是同一条时间线
        // 时任务会自动丢弃这段前缀，不会把两段不同分片拼在一起。
        MediaCache::HlsTrackSeed cacheSeed;
        if (MediaCache::hlsTrackSeedForItem(resolved, &cacheSeed, preResolutionUrl)) {
            seed.sourcePath = cacheSeed.dataPath;
            seed.bytes = cacheSeed.bytes;
            seed.segmentIndex = cacheSeed.segmentIndex;
            seed.fingerprint = cacheSeed.fingerprint;
            seed.cacheBodyPath = cacheSeed.bodyPath;
            hasSeed = true;
        }
    } else if (!hls) {
        // 直链音乐/影视的播放缓存是连续写出的单文件，未完成时可以直接按
        // 已有字节数做 Range 续传。先复制到暂存区，再让 DownloadTask 从
        // 这个字节位置继续，避免同一首歌/同一段视频重复下载前缀。
        const QString partial = MediaCache::partialFileForItem(resolved, preResolutionUrl);
        const qint64 partialBytes = partial.isEmpty() ? 0 : QFileInfo(partial).size();
        if (partialBytes > 0) {
            seed.sourcePath = partial;
            seed.bytes = partialBytes;
            seed.segmentIndex = 0;
            seed.cacheBodyPath = partial;
            hasSeed = true;
        }
    }
    if (hasSeed)
        MVP_LOG_INFO(lcDownloadController) << "复用播放缓存续传前缀" << seed.sourcePath
                                           << seed.bytes << seed.segmentIndex;

    m_manager->enqueue(resolved, source, resolved.headers, target, hls, limit,
                       &queuedPath, &alreadyQueued, hasSeed ? &seed : nullptr,
                       preResolutionUrl);
    if (alreadyQueued) {
        // enqueue 已经发出“该条目已在下载队列中”；这里不能再拿预分配但
        // 未实际使用的 (1) 文件名去提示，否则用户会去找一个不存在的文件。
        return;
    }
    if (queuedPath.isEmpty())
        queuedPath = target;

    if (hlsVideo) {
        emit statusMessage(tr("已加入下载：%1（先写入播放缓存，完成后直接合成 MP4）")
                               .arg(QFileInfo(queuedPath).fileName()));
    } else if (hasSeed) {
        emit statusMessage(tr("已加入下载：%1（先复用播放缓存已完成分片，再补齐剩余部分）")
                               .arg(QFileInfo(queuedPath).fileName()));
    } else if (hls) {
        emit statusMessage(tr("已加入下载：%1（下载暂存完成后自动整合为 MP4）")
                               .arg(QFileInfo(queuedPath).fileName()));
    } else {
        emit statusMessage(tr("已加入下载：%1").arg(QFileInfo(queuedPath).fileName()));
    }
}

/// @brief 把缓存中心的完整缓存导入下载目录。
/// @note 复用 DownloadManager 的缓存复制队列，避免在界面线程直接同步复制
///       几百 MB/几 GB 文件；未完成缓存不能转下载，避免把半截文件当成品。
bool DownloadController::exportCacheEntry(const MediaCache::Entry &entry, QString *error)
{
    auto fail = [error](const QString &message) {
        if (error != nullptr)
            *error = message;
        return false;
    };
    if (m_manager == nullptr)
        return fail(tr("下载管理器尚未初始化"));
    if (!entry.complete || !QFileInfo(entry.bodyPath).isFile()
        || QFileInfo(entry.bodyPath).size() <= 0) {
        return fail(tr("只有完整缓存才能转为下载"));
    }
    if (entry.active)
        return fail(tr("该缓存正在播放，不能同时转下载"));

    const QString root = AppSettings::downloadDir();
    const QString directory =
        DownloadPaths::mediaDirectory(root, entry.type == MediaType::Video);
    if (directory.isEmpty() || !QDir().mkpath(directory))
        return fail(tr("无法创建下载目录：%1").arg(directory));

    QString suffix = entry.extension.trimmed();
    if (suffix.isEmpty())
        suffix = entry.type == MediaType::Video ? QStringLiteral(".mp4")
                                                : QStringLiteral(".mp3");
    if (!suffix.startsWith(QLatin1Char('.')))
        suffix.prepend(QLatin1Char('.'));

    QString fileName = entry.title.trimmed();
    if (fileName.isEmpty())
        fileName = entry.displayName.trimmed();
    if (fileName.isEmpty())
        fileName = tr("未命名");
    fileName = DownloadTask::sanitizeFileName(fileName, suffix);
    const QString target = m_manager->reserveFilePath(directory, fileName);
    if (target.isEmpty())
        return fail(tr("无法为下载分配唯一文件名：%1").arg(directory));

    MediaItem item;
    item.type = entry.type;
    item.title = entry.title.isEmpty() ? entry.displayName : entry.title;
    item.artist = entry.artist;
    item.sourceId = entry.sourceId;
    item.url = entry.url;
    // 缓存条目来自在线播放；地址只用于判断 HLS 和队列身份，不代表重新回源。
    item.online = true;

    QString queuedPath;
    bool alreadyQueued = false;
    const qint64 limit = qint64(AppSettings::downloadLimitMb()) * 1024 * 1024;
    const QString id = m_manager->importFromCache(item, entry.bodyPath, target, limit,
                                                  &queuedPath, &alreadyQueued);
    if (alreadyQueued) {
        emit statusMessage(tr("该条目已在下载队列中：%1")
                               .arg(QFileInfo(queuedPath).fileName()));
        return true;
    }
    if (id.isEmpty())
        return fail(tr("无法从播放缓存生成下载文件"));

    emit statusMessage(tr("已从缓存转为下载：%1")
                           .arg(QFileInfo(queuedPath.isEmpty() ? target : queuedPath)
                                    .fileName()));
    return true;
}

/// @brief 打开下载管理器窗口；已打开时置顶并激活。
void DownloadController::openManager()
{
    if (m_dialog != nullptr) {
        MVP_LOG_DEBUG(lcDownloadController) << "下载管理器已打开，置顶激活";
        m_dialog->show();
        m_dialog->raise();
        m_dialog->activateWindow();
        return;
    }

    auto *dialog = new DownloadManagerDialog(m_manager, this, m_dialogParent);
    MVP_LOG_INFO(lcDownloadController) << "打开下载管理器";
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    m_dialog = dialog;
    if (!m_lastStatus.isEmpty())
        dialog->setStatusMessage(m_lastStatus);
    dialog->show();
}

/// @brief 歌词弹窗的父窗口：优先下载管理器，其次主窗口。
QWidget *DownloadController::lyricsMessageParent() const
{
    if (m_dialog != nullptr)
        return m_dialog.data();
    return m_dialogParent;
}

/// @brief 把下载到的歌词写成音频同名 .lrc。
/// @note 目标已存在且非空时必须由用户确认覆盖；歌词失败不影响音频下载状态。
void DownloadController::saveLyrics(const MediaItem &item, const QString &targetPath,
                                    const QString &text)
{
    const QFileInfo info(targetPath);
    if (info.isFile() && info.size() > 0) {
        const int answer = QMessageBox::question(
            lyricsMessageParent(), tr("歌词文件已存在"),
            tr("《%1》的同名歌词文件已经存在：\n%2\n\n是否用刚下载的歌词覆盖？")
                .arg(item.title, QDir::toNativeSeparators(targetPath)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
        {
            MVP_LOG_INFO(lcDownloadController) << "用户保留已有歌词，不覆盖" << targetPath;
            return;
        }
    }

    QString error;
    if (!LyricsDownloader::writeLyricsFile(targetPath, text, &error)) {
        MVP_LOG_WARNING(lcDownloadController) << "歌词文件写入失败" << targetPath << error;
        QMessageBox::warning(
            lyricsMessageParent(), tr("歌词保存失败"),
            tr("无法写入歌词文件：\n%1\n\n%2").arg(QDir::toNativeSeparators(targetPath),
                                                   error));
        return;
    }
    MVP_LOG_INFO(lcDownloadController) << "歌词文件写入完成" << targetPath;
}

/// @brief 歌词获取失败提示；音频文件已经正常下载，不改变下载任务状态。
void DownloadController::reportLyricsFailure(const MediaItem &item, const QString &message)
{
    MVP_LOG_WARNING(lcDownloadController) << "歌词下载失败" << item.displayName() << message;
    QMessageBox::warning(
        lyricsMessageParent(), tr("歌词下载失败"),
        tr("《%1》的歌词没有下载成功：\n%2\n\n音频文件已正常保存，可稍后手动补歌词。")
            .arg(item.title, message));
}

/// @brief 是否还有进行中的下载任务（退出前提示用）。
bool DownloadController::hasActiveDownloads() const
{
    return activeDownloadCount() > 0;
}

/// @brief 返回进行中的下载任务数。
int DownloadController::activeDownloadCount() const
{
    return m_manager != nullptr ? m_manager->activeCount() : 0;
}

/// @brief 当前队列里是否有同一条影视正在下载。
/// @note 只算真正占用网络/写盘的状态；用户暂停和排队等待不算，否则后台缓存
///       会被一个永远不会开始的任务长期压住。
bool DownloadController::hasActiveDownloadFor(const MediaItem &item) const
{
    if (m_manager == nullptr || item.type != MediaType::Video || !item.online)
        return false;
    const QString identity = mediaIdentity(item);
    const QVector<DownloadJob> &jobs = m_manager->jobs();
    for (const DownloadJob &job : jobs) {
        if (job.status != DownloadJob::Status::Downloading)
            continue;
        if (mediaIdentity(job.item) == identity)
            return true;
    }
    return false;
}

/// @brief 同一影视条目是否已经有成功下载记录。
bool DownloadController::hasCompletedDownloadFor(const MediaItem &item) const
{
    if (m_manager == nullptr || item.type != MediaType::Video || !item.online)
        return false;
    const QString identity = mediaIdentity(item);
    const QVector<DownloadJob> &jobs = m_manager->jobs();
    for (const DownloadJob &job : jobs) {
        if (job.status == DownloadJob::Status::Completed
            && mediaIdentity(job.item) == identity) {
            return true;
        }
    }
    return false;
}

/// @brief 退出前让下载管理器保存快照并停止调度。
void DownloadController::prepareForExit()
{
    MVP_LOG_INFO(lcDownloadController) << "退出前保存下载队列并停止调度";
    if (m_manager != nullptr)
        m_manager->shutdownForExit();
}
