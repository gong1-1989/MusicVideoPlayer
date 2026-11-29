/// @file LyricsService.cpp
/// @brief 在线/本地歌词获取、缓存与载荷解析实现。
#include "lyrics/LyricsService.h"
#include "util/Logging.h"

#include "cache/LyricsCache.h"
#include "lyrics/LyricsText.h"
#include "net/HttpClient.h"
#include "net/NetLimits.h"

#include <QFile>
#include <QLoggingCategory>
#include <QNetworkReply>

Q_LOGGING_CATEGORY(lcLyrics, "mvp.lyrics")

/// @brief 构造歌词服务。
/// @param http 共享 HTTP 客户端，可为空；为空时在线加载直接失败。
/// @param parent 父对象。
LyricsService::LyricsService(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

/// @brief 加载指定歌词地址。
/// @param url 在线或本地歌词地址。
/// @param item 当前媒体条目，用于缓存 key 与后续展示。
/// @note 每次加载先 cancel 上一次请求，防止切歌后旧响应覆盖新歌词。
void LyricsService::load(const QUrl &url, const MediaItem &item)
{
    cancel();

    if (!url.isValid()) {
        emit lyricsReady(QVector<LrcLine>());
        return;
    }
    if (url.isLocalFile()) {
        loadLocalFile(url.toLocalFile());
        return;
    }

    m_item = item;

    // 在线歌词按“条目 + 歌词地址”缓存原始响应体。命中时不需要再打接口，
    // 但仍走同一套解析，JSON 包裹和纯 LRC 两种格式不会走岔。
    if (LyricsCache::isEligible(item)) {
        QByteArray cached;
        if (LyricsCache::load(item, &cached)) {
            MVP_LOG_DEBUG(lcLyrics) << "歌词缓存命中：" << item.displayName();
            deliverPayload(cached);
            return;
        }
    }

    if (m_http == nullptr) {
        // 网络模块不可用时也要给出终态，否则界面会一直停在“正在加载歌词”，
        // 而 failed/ready 两个信号都没有发出。
        MVP_LOG_WARNING(lcLyrics) << "歌词加载失败：网络模块未就绪";
        emit lyricsFailed(tr("网络模块未就绪，无法加载在线歌词"));
        return;
    }

    // 歌词地址来自搜索源返回的字段，必须带上条目可信源站。HttpClient
    // 会据此拒绝公网源把请求引到 127.0.0.1/内网；旧条目没有源站信息时
    // 保持兼容，不额外猜测来源。
    const int generation = m_generation;
    m_reply = m_http->get(url, QByteArray(), QHash<QString, QString>(),
                          NetLimits::kJsonBytes, item.sourceOrigin);
    if (m_reply == nullptr) {
        emit lyricsFailed(tr("歌词请求未能发出"));
        return;
    }
    connect(m_reply, &QNetworkReply::finished, this, [this, generation] {
        onFinished(generation);
    });
}

/// @brief 读取本地 LRC 文件并按字节解析。
/// @param filePath 本地歌词文件绝对路径。
/// @note 读取失败会发 lyricsFailed；空文件按“无歌词”成功返回。
void LyricsService::loadLocalFile(const QString &filePath)
{
    cancel();

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        MVP_LOG_WARNING(lcLyrics) << "打开歌词文件失败：" << filePath << file.errorString();
        emit lyricsFailed(tr("无法读取歌词文件"));
        return;
    }
    const QVector<LrcLine> lines = LrcParser::parseBytes(file.readAll());
    MVP_LOG_DEBUG(lcLyrics) << "本地歌词行数" << lines.size();
    emit lyricsReady(lines);
}

/// @brief 取消当前请求并清空请求上下文。
/// @note 通过递增 generation 让旧回调失效，再 abort/deleteLater 释放回复。
void LyricsService::cancel()
{
    // 每次取消都让旧请求的世代号失效，即使 abort 之后的 finished 回调
    // 迟到，也不会把旧歌词塞进新条目的面板。
    ++m_generation;
    m_item = MediaItem();
    if (m_reply.isNull())
        return;
    QNetworkReply *reply = m_reply.data();
    m_reply = nullptr;
    reply->abort();
    reply->deleteLater();
}

/// @brief 处理网络回复完成。
/// @param generation 发起请求时的世代号。
/// @note 先校验回复仍属于当前请求，再判断 HTTP 状态、大小上限并解析。
void LyricsService::onFinished(int generation)
{
    QNetworkReply *reply = qobject_cast<QNetworkReply *>(sender());
    if (!reply)
        return;
    reply->deleteLater();

    if (generation != m_generation || reply != m_reply)
        return;
    m_reply = nullptr;

    if (!HttpClient::isHttpSuccess(reply)) {
        const QString message = HttpClient::describeError(reply);
        MVP_LOG_WARNING(lcLyrics) << "歌词请求失败：" << message;
        emit lyricsFailed(message);
        return;
    }

    bool tooLarge = false;
    const QByteArray payload =
        HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    if (tooLarge) {
        MVP_LOG_WARNING(lcLyrics) << "歌词响应超过" << NetLimits::kJsonBytes << "字节上限";
        emit lyricsFailed(tr("歌词响应超过 2 MB 上限"));
        return;
    }
    if (payload.isEmpty()) {
        emit lyricsReady(QVector<LrcLine>());
        return;
    }

    // 先落原始响应体再解析：歌词接口返回是否 JSON 包裹由上游决定，
    // 保存原文可以让下次命中和本次在线解析走完全相同的分支。
    if (LyricsCache::isEligible(m_item)
        && LyricsCache::store(m_item, payload)) {
        MVP_LOG_DEBUG(lcLyrics) << "歌词已缓存：" << m_item.displayName();
    }
    deliverPayload(payload);
}

/// @brief 解析响应载荷并发出行数据。
/// @param payload 原始响应体，可能是 JSON 包裹或纯 LRC。
void LyricsService::deliverPayload(const QByteArray &payload)
{
    // JSON 包裹和纯 LRC 的分支统一交给 LyricsText，下载旁车歌词使用同一实现。
    const QVector<LrcLine> lines = LyricsText::parsePayload(payload);
    MVP_LOG_DEBUG(lcLyrics) << "在线歌词行数" << lines.size();
    emit lyricsReady(lines);
}
