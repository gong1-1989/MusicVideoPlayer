#ifndef SOURCEPROBE_H
#define SOURCEPROBE_H

#include "media/MediaItem.h"
#include "net/SourceConfig.h"

#include <QElapsedTimer>
#include <QJsonValue>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

class HttpClient;
class QNetworkReply;
class ConfigSearchProvider;
class MaccmsWebProvider;
class MusicWebProvider;
class QJsonArray;

/// 网站探测：用户只给一个网址，程序试几条常见接口路径，
/// 从返回的 JSON 里反推「结果路径 + 字段对应 + 播放地址形态」，再试搜一次做校验。
/// 命中不了就如实失败，不猜、不半成品落库。
namespace SourceProbe {

struct Attempt
{
    QString url;
    int status = 0;
    QString note;
};

/// 内置的常见接口路径（界面上只读展示，探测时作为兜底候选）
QStringList defaultPaths(MediaType mediaType);

/// 从首页 HTML 里查找站内搜索入口，返回含 {keyword} 的地址模板（按可信度排序）。
/// 顺序是：GET 表单 > POST 表单 > 页面里现成的搜索链接 > 常见路径猜测。
/// 网页型音乐源就是靠它把“首页”变成“可搜的搜索源”。
/// musicHint=true 表示用户已明确选了音乐，此时不看首页关键词，直接生成路径猜测。
QStringList discoverSearchTemplates(const QString &html, const QUrl &baseUrl,
                                    bool musicHint = false);

/// 首页是否具备影视站特征（CMS 署名 / vod 路由 / 播放列表后缀）。
/// 弱词（m3u8 等）单独命中不算，必须再有一条强信号或两个弱词。
bool hasVideoSiteSignals(const QString &html, const QUrl &url);

/// 首页是否只是“下载 App / 推广壳”页面：没有任何音视频痕迹与 vod 路由，
/// 却堆着下载按钮。命中的站点直接早退，不再跑完 20 条候选路径。
bool looksLikeDownloadShell(const QString &html, const QUrl &url);

/// 探测结果的站点类型。ok=true 时是 JsonConfig 或 MaccmsWeb；
/// 失败时用其余枚举告诉界面“缺的是接口、凭据还是网页解析”。
enum class SiteKind
{
    Unknown,
    JsonConfig,
    MaccmsWeb,
    MusicWeb,
    AuthRequired,
    XmlOnly,
    WebOnlyNoApi
};

struct Result
{
    bool ok = false;
    SiteKind siteKind = SiteKind::Unknown;
    MediaType mediaType = MediaType::Music;   ///< 识别出来的类型
    MediaType hintType = MediaType::Music;    ///< 用户选的类型（用来判断要不要自动切换）
    bool autoDetected = false;                ///< 用户没选，或识别结果与所选不同
    QString siteName;            ///< 站点标题（取不到时用 host）
    QUrl siteUrl;                ///< 重定向后的站点地址
    SourceConfig config;         ///< 建议配置（enabled=true，保存后立即生效）
    QStringList sampleTitles;    ///< 试搜到的前几条标题
    int sampleCount = 0;
    int validationPasses = 0;    ///< JSON 完成了几个关键词校验；网页源试搜为 1
    QString validationNote;      ///< “两轮通过”/“仅首轮命中”/“网页试搜命中”
    QString error;               ///< 失败原因
    QVector<Attempt> attempts;   ///< 探测记录，失败时展示给用户
};

class Prober : public QObject
{
    Q_OBJECT

public:
    explicit Prober(HttpClient *http, QObject *parent = nullptr);
    ~Prober() override;

    /// hintType 是用户的选择；autoDetect=true 时会把另一种类型的候选路径也试一遍，
    /// 并按返回数据自动判定到底是影视还是音乐（选错也会纠正）。
    void start(const QUrl &site, MediaType hintType,
               const QStringList &extraPaths = QStringList(), bool autoDetect = false);
    void cancel();

    /// 首页 HTML 是否具备苹果 CMS 网页型的强特征，仅在探测内部使用。
signals:
    void finished(const SourceProbe::Result &result);

private:
    /// 一次候选响应的分类结果；失败分类已由 classifyReply 计入统计并记录尝试。
    enum class ReplyClass
    {
        Usable,
        HttpFailure,
        TooLarge,
        Unauthorized,
        Xml,
        NotJson,
        AuthRequired,
        NoItems
    };
    ReplyClass classifyReply(QNetworkReply *reply, const QString &probeUrl, int status,
                             const QByteArray &payload, bool tooLarge,
                             QJsonArray *items, QString *itemsPath);

    void fetchHome();
    void probeNextCandidate();
    void analyze(const QUrl &url, const QJsonValue &root, int status);
    void validate(const SourceConfig &config, const QString &keyword);
    void startValidation(const SourceConfig &config, const QString &keyword, int pass);
    void tryWebFallback();
    /// 接口型探查失败后，尝试“网页型音乐源”：用首页发现的搜索入口试搜，
    /// 命中且能拿到音频地址才生成源配置。
    void tryMusicWebFallback();
    /// 用给定搜索入口模板做一次网页型音乐试搜；中文关键词搜空时换英文关键词再试。
    void startMusicWebValidation(const QString &tpl);
    /// 首页没有搜索入口时，抓同域 JS bundle 里写死的搜索路径。
    void fetchJsHint(const QUrl &jsUrl);
    /// 首页没有静态搜索入口时，跟一个导航里的“搜索”页再找一次表单；
    /// 结果只补进 m_musicWebTemplates，不改变已有模板的顺序。
    void fetchSearchPageHint(const QUrl &pageUrl);
    void acceptConfig(const SourceConfig &config, const QVector<MediaItem> &items);
    void acceptWebConfig(const SourceConfig &config, const QVector<MediaItem> &items);
    void acceptMusicWebConfig(const SourceConfig &config, const QVector<MediaItem> &items);
    void fail(const QString &error);
    /// 把失败归类成一句用户能看懂、能据此行动的原因
    QString diagnoseFailure() const;
    void done(const Result &result);

    bool budgetLeft() const;
    /// 本轮总预算、为网页源预留的时间、候选阶段可用预算（已扣预留）。
    int budgetMs() const;
    int reserveMs() const;
    int candidateBudgetLeftMs() const;
    void recordAttempt(const QString &url, int status, const QString &note);

    HttpClient *m_http;
    MediaType m_type = MediaType::Music;
    bool m_auto = false;
    QUrl m_site;
    QUrl m_origin;          ///< 用户输入的域名，候选接口优先拼在它上面
    QUrl m_redirectOrigin;  ///< 首页跳转后的域名，仅作兜底
    QString m_siteName;
    QString m_inputPath;        ///< 用户输入的路径，重定向后仍用它识别“这本身就是接口”
    QStringList m_homeApiHints; ///< 首页 HTML 里直接出现的接口路径，优先级高于内置路径
    bool m_webFallbackPossible = false;
    bool m_webFallbackTried = false;
    /// 网页型音乐源：首页里发现的搜索入口模板 + 是否值得试
    QStringList m_musicWebTemplates;
    bool m_musicWebPossible = false;
    bool m_musicWebTried = false;
    int m_musicWebTemplateIndex = 0;
    /// 导航搜索页跟进：抓取在途时试搜要等它回来，不能直接判“不可搜”。
    bool m_musicWebNavPending = false;
    bool m_musicWebDeferred = false;
    int m_musicWebNavIndex = 0;
    QStringList m_musicWebNavCandidates;
    /// 每次跟进导航页自增一次：上一个候选的超时定时器和迟到响应靠它作废。
    int m_musicWebNavToken = 0;
    /// 网页型音乐试搜用的关键词下标：第一个搜空时换一个再试。
    int m_musicWebKeywordIndex = 0;
    /// 本轮已经做了几次网页型试搜（模板数 × 关键词数必须封顶）。
    int m_musicWebValidationCount = 0;
    /// 首页没有静态入口时，扫描同域 JS bundle 找搜索路径。
    QStringList m_musicWebJsCandidates;
    int m_musicWebJsIndex = 0;
    bool m_musicWebJsPending = false;
    int m_musicWebJsToken = 0;

    QStringList m_candidates;
    QVector<MediaType> m_candidateTypes;
    QStringList m_extraPaths;
    int m_candidateIndex = 0;
    /// 本轮候选条数（含路径表、额外路径、首页线索）：探测预算按它自适应，
    /// 路径表外置后条数会变，不能再写死 24/32/40 秒。
    int m_pathCount = 0;
    /// 有效候选拆分：用户给的地址/首页线索是“高价值候选”，按全额额度算时间；
    /// 内置路径表是“盲试候选”，只算半额。写死按条数算时间时，
    /// 表里 6 条基本打不中的旧路径会把真正有用的候选挤掉。
    int m_coreCandidateCount = 0;
    int m_tableCandidateCount = 0;

    // 失败归类：用来把“为什么没探到接口”说清楚，而不是笼统一句话
    bool m_homeOk = false;      ///< 首页是否打得开
    /// 首页被判定为应用下载壳：不再试候选路径，直接用这条结论收尾。
    bool m_shellPage = false;
    int m_connFail = 0;         ///< 连不上（DNS/超时/被断连）
    int m_denied = 0;           ///< 403/401：拒绝程序访问
    int m_unauthorized = 0;     ///< 200 但正文提示 IP 未授权/已到期
    int m_authRequired = 0;     ///< 200 但 JSON 明确说认证失败（Subsonic status=failed）
    int m_notFound = 0;         ///< 404：路径不存在
    int m_notJson = 0;          ///< 200 但返回网页而非 JSON
    int m_xml = 0;              ///< 200 但返回 XML 接口（当前只支持 JSON）
    int m_jsonNoItems = 0;      ///< JSON 解析成功但没有结果数组
    int m_jsonNoFields = 0;     ///< 有数组但猜不出标题/播放地址字段

    QVector<MediaItem> m_validationFirstItems; ///< 二次关键词校验前的首轮结果
    int m_validationPasses = 0;
    QString m_validationNote;

    /// 网页型影视源的轻量试搜对象；只验搜索命中，不抓详情/播放页。
    MaccmsWebProvider *m_webValidator = nullptr;
    /// 网页型音乐源的轻量试搜对象；只抓搜索页 + 前两条详情页。
    MusicWebProvider *m_musicWebValidator = nullptr;

    QElapsedTimer m_clock;
    QPointer<QNetworkReply> m_activeReply;
    QPointer<ConfigSearchProvider> m_validator;

    Result m_result;
    bool m_finished = false;
    /// 每轮探测的唯一代次：旧首页请求迟到时用它识别并丢弃，避免把上一轮
    /// 的响应写进本轮结果；也防止复用 Prober 时旧回调访问已重置的状态。
    int m_runGeneration = 0;
};

} // namespace SourceProbe

Q_DECLARE_METATYPE(SourceProbe::Result)

#endif // SOURCEPROBE_H
