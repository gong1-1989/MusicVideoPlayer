/// @file NeteasePlaylistProvider.cpp
/// @brief 网易云歌单发现：歌单池分页、更新时间排序、随机抽样。
#include "net/NeteasePlaylistProvider.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "util/HeaderPolicy.h"
#include "util/Logging.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QUrl>

#include <algorithm>

Q_LOGGING_CATEGORY(lcNeteasePlaylist, "mvp.net.netease.playlist")

namespace {

QString pageUrl(const QString &urlTemplate, int offset)
{
    QString url = urlTemplate.trimmed();
    if (url.isEmpty()) {
        url = QStringLiteral("https://music.163.com/api/playlist/list?cat=全部"
                             "&order=hot&limit={limit}&offset={offset}");
    }
    url.replace(QStringLiteral("{offset}"), QString::number(offset));
    url.replace(QStringLiteral("{limit}"), QStringLiteral("100"));
    return url;
}

QString creatorName(const QJsonObject &playlist)
{
    const QJsonObject creator = playlist.value(QStringLiteral("creator")).toObject();
    QString name = creator.value(QStringLiteral("nickname")).toString().trimmed();
    if (name.isEmpty())
        name = playlist.value(QStringLiteral("creatorName")).toString().trimmed();
    return name;
}

MediaItem playlistItem(const SourceConfig &config, const QJsonObject &playlist)
{
    MediaItem item;
    const QString id = QString::number(static_cast<qint64>(
        playlist.value(QStringLiteral("id")).toDouble()));
    if (id.isEmpty() || id == QLatin1String("0"))
        return item;

    item.type = MediaType::Music;
    item.streamScope = QStringLiteral("playlist");
    item.title = playlist.value(QStringLiteral("name")).toString().trimmed();
    if (item.title.isEmpty())
        item.title = QObject::tr("未命名歌单");
    item.artist = creatorName(playlist);
    item.playlistId = id;
    item.playlistTrackCount = playlist.value(QStringLiteral("trackCount")).toInt();
    item.playlistUpdateTimeMs = static_cast<qint64>(
        playlist.value(QStringLiteral("updateTime")).toDouble());
    item.playlistPlayCount = static_cast<qint64>(
        playlist.value(QStringLiteral("playCount")).toDouble());
    item.posterUrl = QUrl(playlist.value(QStringLiteral("coverImgUrl")).toString());
    item.webUrl = QUrl(QStringLiteral("https://music.163.com/playlist?id=%1").arg(id));
    // 歌单行本身不可播放；url 用网页地址满足 MediaItem 的有效性校验，
    // 真正的播放由双击后的曲目解析生成。
    item.url = item.webUrl;
    item.sourceId = config.id;
    item.sourceOrigin = HeaderPolicy::originOnly(QUrl(config.urlTemplate));
    item.online = true;
    item.headers = config.headers;
    if (!config.cookie.isEmpty())
        item.headers.insert(QStringLiteral("Cookie"), config.cookie);
    item.headers.insert(QStringLiteral("Referer"), QStringLiteral("https://music.163.com/"));
    item.headers.insert(QStringLiteral("Origin"), QStringLiteral("https://music.163.com"));
    item.description = QObject::tr("网易云歌单");
    return item;
}

} // namespace

NeteasePlaylistProvider::NeteasePlaylistProvider(const SourceConfig &config, HttpClient *http,
                                                 SearchIntent intent, QObject *parent)
    : SearchProviderBase(parent)
    , m_config(config)
    , m_http(http)
    , m_intent(intent == SearchIntent::Random ? SearchIntent::Random : SearchIntent::Latest)
{
}

NeteasePlaylistProvider::~NeteasePlaylistProvider()
{
    abort();
}

void NeteasePlaylistProvider::search(const QString &keyword, int limit)
{
    Q_UNUSED(keyword)
    searchLatest(limit);
}

void NeteasePlaylistProvider::searchLatest(int limit)
{
    if (m_done)
        abort();
    ++m_generation;
    m_done = false;
    m_pending = 0;
    m_failed = 0;
    m_limit = qBound(1, limit, 50);
    m_intent = SearchIntent::Latest;
    m_playlists.clear();
    m_replies.clear();

    if (m_http == nullptr) {
        emit finished(m_config.id, {}, 0, tr("网络模块未就绪"));
        return;
    }
    MVP_LOG_INFO(lcNeteasePlaylist) << "开始抓取最新歌单池，目标" << m_limit << "个";
    for (int offset : {0, 100, 200})
        requestPage(offset, offset / 100);
    finishIfReady();
}

void NeteasePlaylistProvider::searchRandom(int limit)
{
    if (m_done)
        abort();
    ++m_generation;
    m_done = false;
    m_pending = 0;
    m_failed = 0;
    m_limit = qBound(1, limit, 50);
    m_intent = SearchIntent::Random;
    m_playlists.clear();
    m_replies.clear();

    if (m_http == nullptr) {
        emit finished(m_config.id, {}, 0, tr("网络模块未就绪"));
        return;
    }
    MVP_LOG_INFO(lcNeteasePlaylist) << "开始抓取随机热门歌单池，目标" << m_limit << "个";
    requestPage(0, 0);
    finishIfReady();
}

void NeteasePlaylistProvider::abort()
{
    m_done = true;
    ++m_generation;
    const QVector<QPointer<QNetworkReply>> replies = m_replies;
    m_replies.clear();
    for (const QPointer<QNetworkReply> &reply : replies) {
        if (reply != nullptr) {
            reply->abort();
            reply->deleteLater();
        }
    }
    m_pending = 0;
}

void NeteasePlaylistProvider::requestPage(int offset, int pageIndex)
{
    const QString urlText = pageUrl(m_config.playlistUrlTemplate, offset);
    const QUrl url(urlText);
    if (!url.isValid()) {
        ++m_failed;
        return;
    }
    QHash<QString, QString> headers = m_config.headers;
    if (!m_config.cookie.isEmpty())
        headers.insert(QStringLiteral("Cookie"), m_config.cookie);
    headers.insert(QStringLiteral("Referer"), QStringLiteral("https://music.163.com/"));
    headers.insert(QStringLiteral("Origin"), QStringLiteral("https://music.163.com"));

    ++m_pending;
    const quint64 generation = m_generation;
    QNetworkReply *reply = m_http->get(
        url, QByteArray(), headers, NetLimits::kJsonBytes,
        HeaderPolicy::originOnly(QUrl(m_config.urlTemplate)));
    if (reply == nullptr) {
        --m_pending;
        ++m_failed;
        return;
    }
    m_replies.append(reply);
    QPointer<NeteasePlaylistProvider> self(this);
    connect(reply, &QNetworkReply::finished, this,
            [self, reply, generation, pageIndex] {
                if (self.isNull()) {
                    reply->abort();
                    reply->deleteLater();
                    return;
                }
                if (self->m_generation != generation) {
                    reply->deleteLater();
                    return;
                }
                self->onPageFinished(reply, pageIndex);
            });
    Q_UNUSED(pageIndex)
}

void NeteasePlaylistProvider::onPageFinished(QNetworkReply *reply, int pageIndex)
{
    Q_UNUSED(pageIndex)
    --m_pending;
    m_replies.removeAll(reply);

    if (!HttpClient::isHttpSuccess(reply)) {
        MVP_LOG_WARNING(lcNeteasePlaylist) << "歌单池分页请求失败";
        reply->deleteLater();
        ++m_failed;
        finishIfReady();
        return;
    }
    bool tooLarge = false;
    const QByteArray payload =
        HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    reply->deleteLater();
    if (tooLarge) {
        MVP_LOG_WARNING(lcNeteasePlaylist) << "歌单池响应超过大小上限";
        ++m_failed;
        finishIfReady();
        return;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        MVP_LOG_WARNING(lcNeteasePlaylist) << "歌单池响应不是有效 JSON";
        ++m_failed;
        finishIfReady();
        return;
    }
    const QJsonArray playlists =
        document.object().value(QStringLiteral("playlists")).toArray();
    for (const QJsonValue &value : playlists) {
        if (value.isObject())
            m_playlists.append(value.toObject());
    }
    MVP_LOG_DEBUG(lcNeteasePlaylist) << "歌单池分页解析完成，本页"
                                     << playlists.size() << "条，累计"
                                     << m_playlists.size() << "条";
    finishIfReady();
}

void NeteasePlaylistProvider::finishIfReady()
{
    if (m_done || m_pending > 0)
        return;

    QVector<QJsonObject> candidates;
    candidates.reserve(m_playlists.size());
    for (const QJsonObject &playlist : std::as_const(m_playlists)) {
        if (playlist.value(QStringLiteral("id")).toDouble() > 0)
            candidates.append(playlist);
    }

    if (m_intent == SearchIntent::Random) {
        // 太小的歌单没有“整单播放”的意义；如果过滤后为空就退回完整池。
        QVector<QJsonObject> filtered;
        for (const QJsonObject &playlist : std::as_const(candidates)) {
            if (playlist.value(QStringLiteral("trackCount")).toInt() >= 5)
                filtered.append(playlist);
        }
        if (!filtered.isEmpty())
            candidates = filtered;
        for (int i = candidates.size() - 1; i > 0; --i) {
            const int j = QRandomGenerator::global()->bounded(i + 1);
            std::swap(candidates[i], candidates[j]);
        }
    } else {
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const QJsonObject &a, const QJsonObject &b) {
                             return a.value(QStringLiteral("updateTime")).toDouble()
                                    > b.value(QStringLiteral("updateTime")).toDouble();
                         });
    }

    QVector<MediaItem> result;
    result.reserve(qMin(m_limit, candidates.size()));
    for (const QJsonObject &playlist : std::as_const(candidates)) {
        const MediaItem item = playlistItem(m_config, playlist);
        if (item.isValid())
            result.append(item);
        if (result.size() >= m_limit)
            break;
    }

    m_done = true;
    MVP_LOG_INFO(lcNeteasePlaylist) << "歌单发现完成，模式"
                                     << (m_intent == SearchIntent::Random ? "随机" : "最新")
                                     << "候选" << candidates.size() << "个，输出"
                                     << result.size() << "个，失败页" << m_failed;
    if (result.isEmpty()) {
        const QString error = m_failed > 0
                                  ? tr("歌单池请求失败")
                                  : (m_intent == SearchIntent::Random ? tr("没有取到随机歌单")
                                                                     : tr("没有取到最新歌单"));
        emit finished(m_config.id, {}, 0, error);
        return;
    }
    emit finished(m_config.id, result, 0, QString());
}
