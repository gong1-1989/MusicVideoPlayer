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
/// - 探测阶段只抓前两条详情页，验证“搜得到、也拿得到音频”，
///   完整条码留给保存后的“测试”按钮，避免探测卡住。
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
    void fetchDetail(int index);
    void handleDetail(int index, const QString &html, const QUrl &base, bool ok,
                      const QString &error);
    void deliver(const Entry &entry, const QUrl &media);
    void finish(const QString &error);
    void emitProgress();

    QUrl origin() const;

    const SourceConfig m_config;
    HttpClient *m_http = nullptr;

    QString m_keyword;
    int m_limit = 10;
    bool m_validationMode = false;
    int m_detailBudget = 0;         ///< 本次最多抓几条详情页（探测阶段为 2）

    QVector<Entry> m_entries;
    QVector<MediaItem> m_items;
    int m_cursor = 0;
    QString m_firstFailure;         ///< 第一条详情失败原因，整源无果时上报

    QUrl m_searchUrl;
    QUrl m_origin;
    bool m_done = false;
    /// 每轮 search 递增：迟到的旧响应只释放 reply，不再写回结果。
    quint64 m_generation = 0;
};

#endif // MUSICWEBPROVIDER_H
