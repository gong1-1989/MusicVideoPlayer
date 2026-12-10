#ifndef SITERULESET_H
#define SITERULESET_H

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVector>

/// 站点级解析规则：把一个“页面地址”换成该站自己的接口请求，
/// 再从接口响应里取媒体地址。
///
/// 静态正则只能抓到页面 HTML 里写死的地址；音乐门户普遍是 Vue/JS 外壳，
/// 音频地址由前端按歌曲 id 请求接口现取现拼。这类站不是正则写得不够，
/// 而是页面上根本没有地址，只能按站点规则换一条接口请求。
///
/// 规则以 JSON 描述，不写死代码，因此可以由用户导入、按站点增删：
///   hosts          域名通配（`*.kuwo.cn`、`music.163.com`）
///   pathPattern    可选，匹配 path?query 的正则，捕获组供模板 {1}、命名组 {id}
///   request.url    接口地址模板，支持 {1}…{n}、{id}、{page}、{path}、{query}、{host}
///   request.method GET / POST
///   request.body   POST 请求体模板，同样支持占位符
///   request.json   body 是否按 JSON 发送（默认表单）
///   request.headers 该站要求的 Referer/Cookie 等头
///   extract.path   响应 JSON 里的媒体路径，支持 a.b[0].c
///   extract.regex  或改用正则从响应文本里取捕获组 1
///   allowAnyLink   接口给的是不带媒体后缀的流地址时放行
struct SiteRule
{
    QString id;
    QString name;
    QStringList hosts;
    QString pathPattern;

    QString method = QStringLiteral("GET");
    QString urlTemplate;
    QString bodyTemplate;
    bool bodyIsJson = false;
    QHash<QString, QString> headers;

    QString mediaPath;
    QString mediaRegex;
    bool allowAnyLink = false;
    bool builtin = false;
};

/// 规则表。内置规则来自 qrc（随程序分发），用户规则来自 Data/site-rules.json，
/// 同 id 时用户规则覆盖内置规则，便于在不重编译的前提下修正失效站点。
class SiteRuleSet
{
public:
    /// 清空并按内置 + 用户顺序装载；用户文件不存在或解析失败时只保留内置，
    /// 失败原因写进 error 但不阻断启动。
    void load(const QString &userFilePath = QString(), QString *error = nullptr);

    /// 解析一份规则 JSON。builtin 只影响标记，不影响匹配优先级。
    bool loadJson(const QByteArray &data, bool builtin, QString *error = nullptr);

    /// 命中该页面地址的第一条规则；没有则返回 nullptr。
    const SiteRule *match(const QUrl &pageUrl) const;

    /// 把规则渲染成一次真实请求。参数不足时返回 false。
    static bool buildRequest(const SiteRule &rule, const QUrl &pageUrl, QUrl *url,
                             QByteArray *body, QHash<QString, QString> *headers);

    /// 从接口响应里取媒体地址；先 JSON 路径，再正则。
    static QUrl extractMedia(const SiteRule &rule, const QByteArray &payload,
                             const QUrl &pageUrl);

    int size() const { return m_rules.size(); }
    int builtinCount() const;
    int userCount() const;
    QStringList names() const;

private:
    bool matchesHost(const SiteRule &rule, const QString &host) const;

    QVector<SiteRule> m_rules;
};

#endif // SITERULESET_H
