#ifndef NETEASEPLAYLISTRESOLVER_H
#define NETEASEPLAYLISTRESOLVER_H

#include "media/MediaItem.h"
#include "net/SourceConfig.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QVector>

class HttpClient;
class QNetworkReply;

/// 网易云歌单曲目解析器：详情只给前 10 首，必须取 trackIds 再分批请求
/// /api/v3/song/detail，过滤付费/无版权后整单返回，供界面加入音乐列表。
class NeteasePlaylistResolver : public QObject
{
    Q_OBJECT

public:
    explicit NeteasePlaylistResolver(HttpClient *http, QObject *parent = nullptr);
    ~NeteasePlaylistResolver() override;

    /// 解析一个歌单；source 用于取请求头和播放地址模板。
    void resolve(const SourceConfig &source, const QString &playlistId);
    void abort();

signals:
    void tracksReady(const QString &sourceId, const QString &playlistId,
                     const QVector<MediaItem> &items, int skipped,
                     const QString &error);

private:
    void requestPlaylistDetail(const QUrl &url);
    void onPlaylistDetailFinished(QNetworkReply *reply);
    void requestNextSongChunk();
    void onSongChunkFinished(QNetworkReply *reply);
    void finishWithError(const QString &error);
    void finishWithItems();

    HttpClient *m_http = nullptr;
    SourceConfig m_source;
    QString m_playlistId;
    quint64 m_generation = 0;
    bool m_done = false;
    QPointer<QNetworkReply> m_reply;

    QVector<qint64> m_trackIds;
    QVector<qint64> m_chunk;
    int m_nextChunk = 0;
    int m_skipped = 0;
    QHash<qint64, QJsonObject> m_songs;
    QHash<qint64, int> m_privileges;
};

#endif // NETEASEPLAYLISTRESOLVER_H
