#ifndef NETEASEPLAYLISTPROVIDER_H
#define NETEASEPLAYLISTPROVIDER_H

#include "net/SearchProviderBase.h"
#include "net/SearchQuery.h"
#include "net/SourceConfig.h"

#include <QJsonObject>
#include <QPointer>
#include <QVector>

class HttpClient;
class QNetworkReply;

/// 网易云歌单发现源：用歌单池接口取热门歌单，最新模式按 updateTime 本地倒序，
/// 随机模式从池内抽样。歌单行不是可播放条目，双击时由界面另行解析曲目。
class NeteasePlaylistProvider : public SearchProviderBase
{
    Q_OBJECT

public:
    NeteasePlaylistProvider(const SourceConfig &config, HttpClient *http,
                            SearchIntent intent, QObject *parent = nullptr);
    ~NeteasePlaylistProvider() override;

    /// 歌单源只服务最新/随机；普通搜索仍由 ConfigSearchProvider 走歌曲接口。
    void search(const QString &keyword, int limit) override;
    void searchLatest(int limit) override;
    void searchRandom(int limit) override;
    void abort() override;

private:
    void requestPage(int offset, int pageIndex);
    void onPageFinished(QNetworkReply *reply, int pageIndex);
    void finishIfReady();

    SourceConfig m_config;
    HttpClient *m_http = nullptr;
    SearchIntent m_intent = SearchIntent::Latest;
    int m_limit = 20;
    bool m_done = false;
    quint64 m_generation = 0;

    int m_pending = 0;
    int m_failed = 0;
    QVector<QPointer<QNetworkReply>> m_replies;
    QVector<QJsonObject> m_playlists;
};

#endif // NETEASEPLAYLISTPROVIDER_H
