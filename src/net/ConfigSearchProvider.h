#ifndef CONFIGSEARCHPROVIDER_H
#define CONFIGSEARCHPROVIDER_H

#include "media/MediaItem.h"
#include "net/SearchProviderBase.h"
#include "net/SourceConfig.h"

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QVector>

class HttpClient;
class QNetworkReply;

/// 一个由配置描述驱动的搜索源：发请求 → 取 JSON → 按路径取值 → 建 MediaItem。
/// 所有平台差异都写在配置里，这个类本身不含任何平台知识。
class ConfigSearchProvider : public SearchProviderBase
{
    Q_OBJECT

public:
    ConfigSearchProvider(const SourceConfig &config, HttpClient *http, QObject *parent = nullptr);
    ~ConfigSearchProvider() override;

    void search(const QString &keyword, int limit) override;
    void searchLatest(int limit) override;
    void searchRandom(int limit) override;
    void abort() override;

private:
    void startTemplate(const QString &keyword, int limit, const QString &urlTemplate,
                       bool sampleBaseNodes);
    void onReplyFinished();
    /// 最新模式第一档为空时换更宽的时间窗；返回 true 表示已重新发起请求。
    bool retryLatestFallback();

    // 二次解析：搜索命中后取详情换直链，最多 3 路并发；结果按原索引缓存保证顺序
    void launchDetails();
    void onDetailFinished(QNetworkReply *reply, int index, qint64 elapsedMs);
    /// 把“主结果 + 已完成的详情槽”作为快照发给协调器，慢详情不会拖住已解析出的条目
    void emitProgress();
    void finishSearch();
    QVector<MediaItem> buildItems(const MediaItem &base, const QString &stream);

    SourceConfig m_config;
    HttpClient *m_http;
    QPointer<QNetworkReply> m_reply;
    QString m_keyword;
    int m_limit = 20;
    bool m_done = false;
    QUrl m_baseUrl;
    QUrl m_originUrl;               // 搜索接口的源站，用于裁剪 Cookie/Authorization
    QElapsedTimer m_searchTimer;

    /// 最新/随机模式：同一轮内可能按更宽时间窗重试，均为无关键词请求。
    QVector<QString> m_modeFallbacks;
    int m_modeFallbackIndex = 0;
    bool m_latestMode = false;
    bool m_randomMode = false;
    bool m_sampleBaseNodes = false;
    QString m_emptyError;

    QVector<MediaItem> m_result;
    int m_filtered = 0;
    /// 同一次搜索内为每个多集结果分配稳定的折叠键，避免同名剧的不同结果
    /// 被搜索面板误并成一部；只用于当前搜索结果，不写入播放列表。
    int m_collectionSerial = 0;

    QVector<MediaItem> m_pendingBases;
    QVector<QString> m_pendingIds;
    QVector<QString> m_pendingTitles;
    QVector<QString> m_pendingArtists;
    int m_nextDetail = 0;
    int m_activeDetails = 0;
    QVector<QVector<MediaItem>> m_detailBuckets;
    /// 搜索主请求之外，详情请求也必须能取消：否则超时/关闭搜索窗口后
    /// 它们仍在后台跑，并可能在新的搜索开始后回写旧结果。
    QVector<QPointer<QNetworkReply>> m_detailReplies;
};

#endif // CONFIGSEARCHPROVIDER_H
