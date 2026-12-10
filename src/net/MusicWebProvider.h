#ifndef MUSICWEBPROVIDER_H
#define MUSICWEBPROVIDER_H

#include "net/SearchProviderBase.h"
#include "net/SourceConfig.h"

#include <QString>
#include <QUrl>
#include <QVector>

class HttpClient;
class QNetworkReply;

/// 内置网页型音乐源：面向“只有网页、没有公开 JSON 接口”的音乐站。
///
/// 与网页型影视源的区别在于站点没有固定模板：搜索入口由外部解析器探测时
/// 从首页 HTML 里发现（表单 action、站内搜索链接），以含 {keyword} 的地址
/// 模板形式存进 urlTemplate；实现只按“搜索页 → 歌曲详情页 → 音频地址”
/// 这条通用链路抓取，不写死任何一家站点的路径。
///
/// 判定口径：
/// - 搜索页必须能解析出条目（锚文本含关键词或落在详情目录下）；
/// - 详情页必须能用 PageMediaExtractor 取到明确后缀的音频地址；
/// - 探测阶段只抓前两条详情页，并对第一条做一次轻量可播校验（Range 只取首字节），
///   避免把 403 防盗链/过期签名的地址当成“可用源”落库。
class MusicWebProvider : public SearchProviderBase
{
    Q_OBJECT

public:
    /// 搜索页里的一条候选：曲名、歌手、详情页地址。
    struct Entry
    {
        QString title;
        QString artist;
        QUrl detailUrl;
    };

    MusicWebProvider(const SourceConfig &config, HttpClient *http, QObject *parent = nullptr);

    void search(const QString &keyword, int limit) override;
    void abort() override;

    /// 探测阶段只抓搜索页 + 前两条详情页，只验“搜得到、拿得到音频”。
    void setValidationMode(bool enabled) { m_validationMode = enabled; }

    // ------------------------------------------------------------ 纯解析
    // 下面三个函数不联网，供单元测试直接喂 HTML 验证规则。

    /// 从搜索结果页里取歌曲条目（去导航、同域、去重、按可信度排序）。
    static QVector<Entry> parseSearchPage(const QString &html, const QUrl &base,
                                          const QString &keyword, int limit);

    /// 从“歌名 - 歌手”“歌名_歌手|站点”一类文本里拆出曲名与歌手。
    static void splitTitleArtist(const QString &raw, QString *title, QString *artist);

    /// 取详情页 <title> 的纯文本，用于补齐列表页缺失的曲名/歌手。
    static QString detailTitleText(const QString &html);

private:
    void fetchSearch();
    void handleSearch(const QString &html, const QUrl &base, bool ok, const QString &error);
    /// 详情页抓取：3 路并发（探测期 2 路），按索引回填，结果仍按搜索页顺序输出。
    void pumpDetails();
    void fetchDetail(int index);
    void handleDetail(int index, const QString &html, const QUrl &base, bool ok,
                      const QString &error);
    /// 探测期的轻量可播校验：Range 只取首字节，确认不是 403/HTML 登录页。
    void verifyMedia(int index, const Entry &entry, const QUrl &media, const QUrl &referer);
    void completeDetail(int index, const Entry &entry, const QUrl &media,
                        const QString &failure);
    void flushSlots();
    MediaItem makeItem(const Entry &entry, const QUrl &media) const;
    void finish(const QString &error);
    void emitProgress();

    QUrl origin() const;

    const SourceConfig m_config;
    HttpClient *m_http = nullptr;

    QString m_keyword;
    int m_limit = 10;
    bool m_validationMode = false;
    int m_detailBudget = 0;         ///< 本次最多抓几条详情页（探测阶段为 2）
    int m_verifyBudget = 0;         ///< 本次最多做几次可播校验（只有探测期 > 0）

    QVector<Entry> m_entries;
    QVector<MediaItem> m_items;
    /// 按索引记录每条详情页的结局：0 未完成、1 已取到音频、2 失败。
    QVector<char> m_slotState;
    QVector<MediaItem> m_slotItems;
    int m_nextDetail = 0;           ///< 下一个要发起的详情页索引
    int m_inFlight = 0;             ///< 在途详情页请求数
    int m_flushCursor = 0;          ///< 已连续输出到第几条
    QString m_firstFailure;         ///< 第一条详情失败原因，整源无果时上报

    QUrl m_searchUrl;
    QUrl m_origin;
    bool m_done = false;
    /// 每轮 search 递增：迟到的旧响应只释放 reply，不再写回结果。
    quint64 m_generation = 0;
};

#endif // MUSICWEBPROVIDER_H
