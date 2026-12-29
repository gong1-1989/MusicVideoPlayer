/// @file HlsCacheCoordinator.cpp
/// @brief HLS 播放缓存与下载缓存的单实例串行调度实现。
#include "cache/HlsCacheCoordinator.h"

#include "cache/HlsCacheBuilder.h"
#include "cache/MediaCache.h"
#include "util/Logging.h"

#include <QLoggingCategory>
#include <QTimer>

#include <utility>

Q_LOGGING_CATEGORY(lcHlsCoordinator, "mvp.cache.hls.coordinator")

HlsCacheCoordinator::HlsCacheCoordinator(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_builder(new HlsCacheBuilder(http, this))
{
    // 协调器只负责排队和生命周期；真正的分片下载/转封装仍由唯一的构建器
    // 执行。构建器信号按请求 serial 过滤，取消后迟到的回调不会污染新任务。
}

HlsCacheCoordinator::~HlsCacheCoordinator()
{
    shutdown();
}

QString HlsCacheCoordinator::playbackRequestId()
{
    return QStringLiteral("playback");
}

void HlsCacheCoordinator::setPlaybackTrackResolvers(UrlResolver video, UrlResolver audio)
{
    m_builder->setPlaybackTrackResolvers(std::move(video), std::move(audio));
}

void HlsCacheCoordinator::setProxyUrlResolver(ProxyUrlResolver resolver)
{
    m_builder->setProxyUrlResolver(std::move(resolver));
}

/// @brief 申请当前播放条目的完整缓存。
/// @note 已有完整正文时不再启动构建器：播放器会直接读本地文件，协调器
///       没必要再拉一遍上游。播放请求优先于下载请求，必要时让下载任务
///       保存续传点后排回队首。
bool HlsCacheCoordinator::requestPlayback(const MediaItem &item, const QUrl &sourceUrl)
{
    if (m_shuttingDown || !item.isValid() || !item.online
        || item.type != MediaType::Video) {
        return false;
    }
    if (!MediaCache::completeFileForItem(item).isEmpty())
        return false;

    const QString requestId = playbackRequestId();

    // 正在跑下载缓存时，播放请求先把它停到续传点，再让播放任务抢占。
    if (m_active && !m_active->playback)
        preemptActiveForPlayback();

    if (m_active && m_active->playback) {
        if (mediaIdentity(m_active->item) == mediaIdentity(item)
            && m_active->sourceUrl == sourceUrl) {
            return true;
        }
        // 同一协调器只保留当前播放条目。切换条目时保留上一条目的分片，
        // 下次回到它仍可续传，但不能继续占用网络。
        cancelRequest(requestId);
    }

    removePending(requestId);

    Request request;
    request.id = requestId;
    request.item = item;
    request.sourceUrl = sourceUrl;
    request.playback = true;
    // 播放会话仍拿着代理地址，缓存完成后要保留轨道/索引到切换条目或退出。
    request.options.retainCompletedTrackFiles = true;
    m_pending.prepend(request);
    scheduleStart();
    return true;
}

/// @brief 提交下载缓存请求；实际启动可能延后到当前播放缓存结束。
bool HlsCacheCoordinator::requestDownload(const QString &requestId,
                                          const MediaItem &item,
                                          const QUrl &sourceUrl,
                                          const Options &options)
{
    if (m_shuttingDown || requestId.isEmpty()
        || requestId == playbackRequestId() || !item.isValid() || !item.online
        || item.type != MediaType::Video) {
        return false;
    }

    if (m_active && m_active->id == requestId) {
        detachBuilder();
        m_active.reset();
        m_builder->stopForExit();
    }
    removePending(requestId);

    Request request;
    request.id = requestId;
    request.item = item;
    request.sourceUrl = sourceUrl;
    request.options = options;
    m_pending.append(request);
    scheduleStart();
    return true;
}

void HlsCacheCoordinator::cancelRequest(const QString &requestId)
{
    if (requestId.isEmpty())
        return;
    removePending(requestId);
    if (!m_active || m_active->id != requestId)
        return;

    detachBuilder();
    const MediaItem cancelledItem = m_active->item;
    m_active.reset();
    markActiveBuildPath(QString());
    // 暂停/切换/退出都只保留轨道续传现场，不删除 media-cache 分片。
    m_builder->stopForExit();
    emit requestCancelled(requestId, cancelledItem);
    scheduleStart();
}

void HlsCacheCoordinator::cancelPlayback()
{
    cancelRequest(playbackRequestId());
}

void HlsCacheCoordinator::shutdown()
{
    m_shuttingDown = true;
    m_startScheduled = false;
    m_pending.clear();
    if (!m_active)
        return;
    detachBuilder();
    m_active.reset();
    markActiveBuildPath(QString());
    m_builder->stopForExit();
}

bool HlsCacheCoordinator::isActive(const QString &requestId) const
{
    return m_active && m_active->id == requestId;
}

/// @brief 把启动延后到事件循环，避免在构建器完成/失败信号栈里同步重入。
void HlsCacheCoordinator::scheduleStart()
{
    if (m_startScheduled || m_shuttingDown)
        return;
    m_startScheduled = true;
    QTimer::singleShot(0, this, &HlsCacheCoordinator::startNext);
}

void HlsCacheCoordinator::startNext()
{
    m_startScheduled = false;
    if (m_shuttingDown || m_active || m_pending.isEmpty())
        return;

    Request request = m_pending.takeFirst();
    request.serial = ++m_nextSerial;
    m_active = request;
    const bool started = startRequest(request);
    // start() 可能同步发 failed（例如身份写入失败），此时 finishActive 已经
    // 清掉 m_active 并排了下一个；不能再补发 requestStarted。
    if (!m_active)
        return;
    if (!started) {
        rejectActive(tr("HLS 缓存构建器无法启动"));
        return;
    }
    MVP_LOG_INFO(lcHlsCoordinator) << "启动 HLS 缓存任务" << request.id
                                      << request.item.displayName()
                                      << (request.playback ? "播放" : "下载");
    emit requestStarted(request.id, request.item);
}

/// @brief 为当前活动请求重新配置唯一的构建器并挂接信号。
/// @note 每次启动前先断开旧请求的信号，构建器取消后迟到的 completed/failed
///       不会落到新任务上。
bool HlsCacheCoordinator::startRequest(const Request &request)
{
    m_builder->setTracksOnly(request.options.tracksOnly);
    m_builder->setPreferHighestVariant(request.options.preferHighestVariant);
    m_builder->setMaxBytes(request.options.maxBytes);
    m_builder->setRateLimiter(request.options.rateLimiter);
    m_builder->setRetainCompletedTrackFiles(
        request.options.retainCompletedTrackFiles);
    attachBuilder(request);
    const bool started = m_builder->start(request.item, request.sourceUrl);
    // 构建器一旦启动就在往条目缓存目录里写字（播放任务逐片写分片，下载任务
    // 写轨道与合成正文），而删除入口只能看到“正在播放”的活动正文：HLS 播放
    // 读的是代理流、下载任务更是没有播放器，两者都不登记的话，缓存中心删除、
    // 删播放列表条目、下载完成清理都能把正在写的目录整目录删掉。
    // 必须再确认这次请求仍是活动请求：start() 可能同步发 failed（例如身份
    // 写入失败），那时 finishActive() 已经把 m_active 清掉；此时再登记就会
    // 留下一条永远无人撤销的保护，目录之后再也删不掉。
    if (started && m_active && m_active->serial == request.serial)
        markActiveBuildPath(MediaCache::filePathForItem(request.item));
    return started;
}

/// @brief 向 MediaCache 登记/清除“构建器正在写”的缓存目录。
/// @param buildPath 空串表示清除；只清除本协调器自己登记的那一份，
///        避免把别的任务（例如下载缓存）的登记误清掉。
void HlsCacheCoordinator::markActiveBuildPath(const QString &buildPath)
{
    if (m_registeredBuildPath == buildPath)
        return;
    m_registeredBuildPath = buildPath;
    MediaCache::setActiveCacheBuildPath(buildPath);
}

void HlsCacheCoordinator::attachBuilder(const Request &request)
{
    disconnect(m_builder, nullptr, this, nullptr);
    const QString requestId = request.id;
    const quint64 serial = request.serial;
    auto current = [this, requestId, serial] {
        return m_active && m_active->id == requestId && m_active->serial == serial;
    };

    connect(m_builder, &HlsCacheBuilder::progressChanged, this,
            [this, current](const MediaItem &item, int percent, const QString &detail,
                            qint64 received, qint64 total) {
                if (!current())
                    return;
                emit progressChanged(m_active->id, item, percent, detail, received, total);
            });
    connect(m_builder, &HlsCacheBuilder::completed, this,
            [this, current](const MediaItem &item, const QString &cachePath) {
                if (!current())
                    return;
                // 构建器信号参数可能直接引用其成员；finishActive() 会 stopForExit
                // 并清空会话字段，必须先拷贝再发信号，否则下游收到空路径。
                const QString requestId = m_active->id;
                const MediaItem finishedItem = item;
                const QString finishedPath = cachePath;
                finishActive();
                emit completed(requestId, finishedItem, finishedPath);
            });
    connect(m_builder, &HlsCacheBuilder::tracksReady, this,
            [this, current](const MediaItem &item, const QString &videoPath,
                            const QString &audioPath, bool hasAudio,
                            const QString &subtitlePath,
                            const QString &subtitleLanguage,
                            const QString &subtitleName) {
                if (!current())
                    return;
                // 同上：videoPath/audioPath 是构建器成员引用，stopForExit 会重置。
                const QString requestId = m_active->id;
                const MediaItem finishedItem = item;
                const QString finishedVideo = videoPath;
                const QString finishedAudio = audioPath;
                const bool finishedHasAudio = hasAudio;
                const QString finishedSubtitle = subtitlePath;
                const QString finishedLanguage = subtitleLanguage;
                const QString finishedName = subtitleName;
                finishActive();
                emit tracksReady(requestId, finishedItem, finishedVideo, finishedAudio,
                                 finishedHasAudio, finishedSubtitle, finishedLanguage,
                                 finishedName);
            });
    connect(m_builder, &HlsCacheBuilder::failed, this,
            [this, current](const MediaItem &item, const QString &message) {
                if (!current())
                    return;
                const QString requestId = m_active->id;
                const MediaItem finishedItem = item;
                const QString finishedMessage = message;
                finishActive();
                emit failed(requestId, finishedItem, finishedMessage);
            });
    connect(m_builder, &HlsCacheBuilder::snapshotUnsupported, this,
            [this, current](const MediaItem &item, const QString &message) {
                if (!current())
                    return;
                // snapshotUnsupported 后构建器还会发 failed，终止状态交给 failed
                // 统一回收；这里只把“需要用户确认强制下载”的原因转给下载侧。
                emit snapshotUnsupported(m_active->id, item, message);
            });
}

/// @brief 断开构建器信号；构建器内部任务仍由 stopForExit/cancel 管理。
void HlsCacheCoordinator::detachBuilder()
{
    if (m_builder != nullptr)
        disconnect(m_builder, nullptr, this, nullptr);
}

/// @brief 活动请求进入终态：断开信号、清空会话、排队下一个。
/// @note 由构建器信号触发时只推迟启动下一个，绝不在原信号栈里同步 start()。
void HlsCacheCoordinator::finishActive()
{
    if (!m_active)
        return;
    detachBuilder();
    m_active.reset();
    markActiveBuildPath(QString());
    // completed/tracksReady/failed 都已经停掉网络任务；这里只清会话字段，
    // 保留轨道文件供播放代理和下载合成继续读取。
    m_builder->stopForExit();
    scheduleStart();
}

/// @brief 构建器拒绝启动：回传专用信号让下载侧回退旧 TS 链路。
void HlsCacheCoordinator::rejectActive(const QString &message)
{
    if (!m_active)
        return;
    const QString requestId = m_active->id;
    const MediaItem item = m_active->item;
    detachBuilder();
    m_active.reset();
    markActiveBuildPath(QString());
    m_builder->stopForExit();
    MVP_LOG_WARNING(lcHlsCoordinator) << "HLS 缓存任务被拒绝" << requestId
                                        << item.displayName() << message;
    emit requestRejected(requestId, item, message);
    scheduleStart();
}

/// @brief 播放抢占下载：先把下载任务完整保留并排回队首。
void HlsCacheCoordinator::preemptActiveForPlayback()
{
    if (!m_active || m_active->playback)
        return;

    Request interrupted = *m_active;
    detachBuilder();
    m_active.reset();
    // 被让路的下载已经停止写盘，必须同步撤销“正在写”的登记，否则它会一直
    // 被当成写入中，排队期间用户删这条缓存会被无理由拒绝。
    markActiveBuildPath(QString());
    m_builder->stopForExit();
    removePending(interrupted.id);
    m_pending.prepend(interrupted);
    MVP_LOG_INFO(lcHlsCoordinator) << "播放缓存抢占下载缓存，下载任务保存续传点后排队："
                                      << interrupted.id << interrupted.item.displayName();
}

void HlsCacheCoordinator::removePending(const QString &requestId)
{
    for (int i = m_pending.size() - 1; i >= 0; --i) {
        if (m_pending.at(i).id == requestId)
            m_pending.removeAt(i);
    }
}
