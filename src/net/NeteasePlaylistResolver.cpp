/// @file NeteasePlaylistResolver.cpp
/// @brief 网易云歌单曲目解析：trackIds 分批取详情，过滤付费/无版权。
#include "net/NeteasePlaylistResolver.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "util/HeaderPolicy.h"
#include "util/Logging.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkReply>
#include <QUrl>
#include <QUrlQuery>

Q_LOGGING_CATEGORY(lcNeteaseTracks, "mvp.net.netease.tracks")

namespace {

QString templateUrl(const QHash<QString, QString> &fields, const QString &key,
                    const QString &fallback, const QString &id)
{
    QString value = fields.value(key).trimmed();
    if (value.startsWith(QLatin1Char('@')))
        value.remove(0, 1);
    if (value.isEmpty())
        value = fallback;
    value.replace(QStringLiteral("{id}"), id);
    return value;
}

QHash<QString, QString> requestHeaders(const SourceConfig &source)
{
    QHash<QString, QString> headers = source.headers;
    if (!source.cookie.isEmpty())
        headers.insert(QStringLiteral("Cookie"), source.cookie);
    headers.insert(QStringLiteral("Referer"), QStringLiteral("https://music.163.com/"));
    headers.insert(QStringLiteral("Origin"), QStringLiteral("https://music.163.com"));
    return headers;
}

QUrl sourceOrigin(const SourceConfig &source)
{
    const QUrl configured(source.urlTemplate);
    if (configured.isValid())
        return HeaderPolicy::originOnly(configured);
    return QUrl(QStringLiteral("https://music.163.com/"));
}

} // namespace

NeteasePlaylistResolver::NeteasePlaylistResolver(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

NeteasePlaylistResolver::~NeteasePlaylistResolver()
{
    abort();
}

void NeteasePlaylistResolver::resolve(const SourceConfig &source, const QString &playlistId)
{
    abort();
    ++m_generation;
    m_done = false;
    m_source = source;
    m_playlistId = playlistId.trimmed();
    m_trackIds.clear();
    m_chunk.clear();
    m_nextChunk = 0;
    m_skipped = 0;
    m_songs.clear();
    m_privileges.clear();

    if (m_http == nullptr || m_playlistId.isEmpty()) {
        finishWithError(tr("歌单信息不完整"));
        return;
    }
    MVP_LOG_INFO(lcNeteaseTracks) << "开始解析歌单，ID" << m_playlistId;
    const QUrl url(QStringLiteral("https://music.163.com/api/v3/playlist/detail?id=%1&n=1000")
                       .arg(m_playlistId));
    requestPlaylistDetail(url);
}

void NeteasePlaylistResolver::abort()
{
    m_done = true;
    ++m_generation;
    if (m_reply != nullptr) {
        QNetworkReply *reply = m_reply.data();
        m_reply = nullptr;
        reply->abort();
        reply->deleteLater();
    }
}

void NeteasePlaylistResolver::requestPlaylistDetail(const QUrl &url)
{
    const quint64 generation = m_generation;
    const QUrl origin = sourceOrigin(m_source);
    m_reply = m_http->get(url, QByteArray(), requestHeaders(m_source),
                          NetLimits::kJsonBytes, origin);
    if (m_reply == nullptr) {
        finishWithError(tr("歌单详情请求未发出"));
        return;
    }
    QPointer<NeteasePlaylistResolver> self(this);
    connect(m_reply.data(), &QNetworkReply::finished, this, [self, generation] {
        if (self.isNull() || self->m_generation != generation)
            return;
        QNetworkReply *reply = self->m_reply.data();
        self->m_reply = nullptr;
        if (reply == nullptr)
            return;
        reply->deleteLater();
        self->onPlaylistDetailFinished(reply);
    });
}

void NeteasePlaylistResolver::onPlaylistDetailFinished(QNetworkReply *reply)
{
    if (m_done)
        return;
    if (!HttpClient::isHttpSuccess(reply)) {
        finishWithError(HttpClient::describeError(reply));
        return;
    }
    bool tooLarge = false;
    const QByteArray payload =
        HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    if (tooLarge) {
        finishWithError(tr("歌单详情超过 2 MB 上限"));
        return;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        finishWithError(tr("歌单详情不是 JSON"));
        return;
    }
    const QJsonObject playlist =
        document.object().value(QStringLiteral("playlist")).toObject();
    const QJsonArray trackIds = playlist.value(QStringLiteral("trackIds")).toArray();
    if (trackIds.isEmpty()) {
        finishWithError(tr("歌单没有曲目"));
        return;
    }
    m_trackIds.reserve(trackIds.size());
    for (const QJsonValue &value : trackIds) {
        const qint64 id = static_cast<qint64>(value.toObject()
                                                  .value(QStringLiteral("id"))
                                                  .toDouble());
        if (id > 0)
            m_trackIds.append(id);
    }
    if (m_trackIds.isEmpty()) {
        finishWithError(tr("歌单曲目 ID 无效"));
        return;
    }
    MVP_LOG_INFO(lcNeteaseTracks) << "歌单详情解析完成，曲目 ID"
                                   << m_trackIds.size() << "个";
    requestNextSongChunk();
}

void NeteasePlaylistResolver::requestNextSongChunk()
{
    if (m_done)
        return;
    if (m_nextChunk >= m_trackIds.size()) {
        finishWithItems();
        return;
    }
    const int end = qMin(m_nextChunk + 50, m_trackIds.size());
    const int chunkSize = end - m_nextChunk;
    m_chunk.clear();
    QJsonArray body;
    for (int i = m_nextChunk; i < end; ++i) {
        QJsonObject entry;
        entry.insert(QStringLiteral("id"), m_trackIds.at(i));
        body.append(entry);
    }
    m_nextChunk = end;

    QUrl url(QStringLiteral("https://music.163.com/api/v3/song/detail"));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("c"),
                       QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact)));
    url.setQuery(query);

    const quint64 generation = m_generation;
    const QUrl origin = sourceOrigin(m_source);
    m_reply = m_http->get(url, QByteArray(), requestHeaders(m_source),
                          NetLimits::kJsonBytes, origin);
    if (m_reply == nullptr) {
        m_skipped += chunkSize;
        requestNextSongChunk();
        return;
    }
    QPointer<NeteasePlaylistResolver> self(this);
    connect(m_reply.data(), &QNetworkReply::finished, this, [self, generation] {
        if (self.isNull() || self->m_generation != generation)
            return;
        QNetworkReply *reply = self->m_reply.data();
        self->m_reply = nullptr;
        if (reply == nullptr)
            return;
        reply->deleteLater();
        self->onSongChunkFinished(reply);
    });
}

void NeteasePlaylistResolver::onSongChunkFinished(QNetworkReply *reply)
{
    if (m_done)
        return;
    if (!HttpClient::isHttpSuccess(reply)) {
        // 单批失败不放弃整单：其余批次的曲目仍然可以播放。
        MVP_LOG_WARNING(lcNeteaseTracks) << "歌曲详情分批请求失败，跳过当前批次";
        ++m_skipped;
        requestNextSongChunk();
        return;
    }
    bool tooLarge = false;
    const QByteArray payload =
        HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    if (tooLarge) {
        MVP_LOG_WARNING(lcNeteaseTracks) << "歌曲详情分批响应超过大小上限";
        ++m_skipped;
        requestNextSongChunk();
        return;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        MVP_LOG_WARNING(lcNeteaseTracks) << "歌曲详情分批响应不是有效 JSON";
        ++m_skipped;
        requestNextSongChunk();
        return;
    }
    const QJsonArray privileges =
        document.object().value(QStringLiteral("privileges")).toArray();
    for (const QJsonValue &value : privileges) {
        const QJsonObject privilege = value.toObject();
        const qint64 id = static_cast<qint64>(privilege.value(QStringLiteral("id")).toDouble());
        if (id > 0)
            m_privileges.insert(id, privilege.value(QStringLiteral("pl")).toInt());
    }
    const QJsonArray songs = document.object().value(QStringLiteral("songs")).toArray();
    for (const QJsonValue &value : songs) {
        const QJsonObject song = value.toObject();
        const qint64 id = static_cast<qint64>(song.value(QStringLiteral("id")).toDouble());
        if (id > 0)
            m_songs.insert(id, song);
    }
    MVP_LOG_DEBUG(lcNeteaseTracks) << "歌曲详情分批解析完成，本批"
                                   << songs.size() << "首，累计"
                                   << m_songs.size() << "首";
    requestNextSongChunk();
}

void NeteasePlaylistResolver::finishWithItems()
{
    if (m_done)
        return;
    m_done = true;

    QVector<MediaItem> result;
    result.reserve(m_songs.size());
    for (qint64 id : std::as_const(m_trackIds)) {
        const auto found = m_songs.constFind(id);
        if (found == m_songs.cend())
            continue;
        const QJsonObject &song = found.value();
        const int fee = song.value(QStringLiteral("fee")).toInt();
        const int pl = m_privileges.value(id, 0);
        if (fee == 1 || (fee == 4 && pl <= 0))
            continue;

        const QString idText = QString::number(id);
        MediaItem item;
        item.type = MediaType::Music;
        item.title = song.value(QStringLiteral("name")).toString().trimmed();
        if (item.title.isEmpty())
            continue;
        QStringList artists;
        for (const QJsonValue &artist : song.value(QStringLiteral("ar")).toArray()) {
            const QString name = artist.toObject().value(QStringLiteral("name")).toString().trimmed();
            if (!name.isEmpty())
                artists.append(name);
        }
        item.artist = artists.join(QStringLiteral("/"));
        item.durationMs = static_cast<qint64>(song.value(QStringLiteral("dt")).toDouble());
        item.streamScope.clear();
        item.url = QUrl(templateUrl(m_source.fields, QStringLiteral("streamUrl"),
                                    QStringLiteral("https://music.163.com/song/media/outer/url?id={id}.mp3"),
                                    idText));
        item.lyricUrl = QUrl(templateUrl(m_source.fields, QStringLiteral("lyricUrl"),
                                         QStringLiteral("https://music.163.com/api/song/lyric?lv=-1&kv=-1&tv=-1&id={id}"),
                                         idText));
        item.webUrl = QUrl(templateUrl(m_source.fields, QStringLiteral("webUrl"),
                                       QStringLiteral("https://music.163.com/song?id={id}"), idText));
        item.sourceId = m_source.id;
        item.sourceOrigin = sourceOrigin(m_source);
        item.online = true;
        item.headers = requestHeaders(m_source);
        result.append(item);
    }

    const QString error = result.isEmpty() ? tr("歌单里没有可播放曲目") : QString();
    const int skipped = m_trackIds.size() - result.size();
    MVP_LOG_INFO(lcNeteaseTracks) << "歌单解析完成，曲目" << m_trackIds.size()
                                  << "个，可播放" << result.size() << "首，跳过"
                                  << skipped << "首";
    emit tracksReady(m_source.id, m_playlistId, result, skipped, error);
}

void NeteasePlaylistResolver::finishWithError(const QString &error)
{
    if (m_done)
        return;
    m_done = true;
    MVP_LOG_WARNING(lcNeteaseTracks) << "歌单解析失败：" << error;
    emit tracksReady(m_source.id, m_playlistId, {}, 0, error);
}
