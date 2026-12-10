#include "net/SiteRuleSet.h"

#include "net/ConfigMapper.h"
#include "util/Logging.h"
#include "storage/StoragePaths.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrlQuery>

#include <QLoggingCategory>

#include <algorithm>

Q_LOGGING_CATEGORY(lcSiteRules, "mvp.net.site")

namespace {

QString normalizeHost(const QString &host)
{
    return host.trimmed().toLower();
}

/// 域名通配：`*` 匹配任意子域，其余部分按字面比较。
bool hostMatches(const QString &pattern, const QString &host)
{
    if (pattern.isEmpty() || host.isEmpty())
        return false;
    QString escaped = QRegularExpression::escape(pattern.toLower());
    escaped.replace(QLatin1String("\\*"), QLatin1String("[a-z0-9.-]*"));
    return QRegularExpression(QStringLiteral("^%1$").arg(escaped)).match(host).hasMatch();
}

QStringList readHosts(const QJsonObject &object)
{
    QStringList hosts;
    const QJsonValue single = object.value(QStringLiteral("host"));
    if (single.isString())
        hosts << single.toString();
    for (const QJsonValue &value : object.value(QStringLiteral("hosts")).toArray()) {
        if (value.isString())
            hosts << value.toString();
    }
    hosts.removeAll(QString());
    return hosts;
}

SiteRule ruleFromJson(const QJsonObject &object, bool builtin, bool *ok)
{
    SiteRule rule;
    rule.builtin = builtin;
    rule.hosts = readHosts(object);
    rule.id = object.value(QStringLiteral("id")).toString();
    rule.name = object.value(QStringLiteral("name")).toString();
    rule.pathPattern = object.value(QStringLiteral("pathPattern")).toString();

    const QJsonObject request = object.value(QStringLiteral("request")).toObject();
    rule.method = request.value(QStringLiteral("method")).toString(QStringLiteral("GET")).toUpper();
    rule.urlTemplate = request.value(QStringLiteral("url")).toString();
    rule.bodyTemplate = request.value(QStringLiteral("body")).toString();
    rule.bodyIsJson = request.value(QStringLiteral("json")).toBool(false);
    const QJsonObject headers = request.value(QStringLiteral("headers")).toObject();
    for (auto it = headers.begin(); it != headers.end(); ++it) {
        if (it.value().isString())
            rule.headers.insert(it.key(), it.value().toString());
    }

    const QJsonObject extract = object.value(QStringLiteral("extract")).toObject();
    rule.mediaPath = extract.value(QStringLiteral("path")).toString();
    rule.mediaRegex = extract.value(QStringLiteral("regex")).toString();
    rule.allowAnyLink = extract.value(QStringLiteral("allowAnyLink")).toBool(false)
                        || object.value(QStringLiteral("allowAnyLink")).toBool(false);

    if (rule.id.isEmpty())
        rule.id = rule.name;
    *ok = !rule.hosts.isEmpty() && !rule.urlTemplate.isEmpty()
          && (!rule.mediaPath.isEmpty() || !rule.mediaRegex.isEmpty());
    return rule;
}

QHash<QString, QString> templateVars(const SiteRule &rule, const QUrl &pageUrl,
                                     bool *matched)
{
    QHash<QString, QString> vars;
    vars.insert(QStringLiteral("page"), QString::fromLatin1(pageUrl.toEncoded()));
    vars.insert(QStringLiteral("path"), pageUrl.path());
    vars.insert(QStringLiteral("query"), pageUrl.query());
    vars.insert(QStringLiteral("host"), pageUrl.host());
    *matched = true;
    if (rule.pathPattern.isEmpty())
        return vars;

    const QString route = pageUrl.path() + QLatin1Char('?') + pageUrl.query();
    const QRegularExpression expression(rule.pathPattern);
    const QRegularExpressionMatch match = expression.match(route);
    if (!match.hasMatch()) {
        *matched = false;
        vars.clear();
        return vars;
    }
    const QStringList captures = match.capturedTexts();
    for (int index = 1; index < captures.size(); ++index)
        vars.insert(QString::number(index), captures.at(index));
    const QStringList names = expression.namedCaptureGroups();
    for (int index = 1; index < names.size() && index < captures.size(); ++index) {
        if (!names.at(index).isEmpty())
            vars.insert(names.at(index), captures.at(index));
    }
    return vars;
}

} // namespace

bool SiteRuleSet::matchesHost(const SiteRule &rule, const QString &host) const
{
    for (const QString &pattern : rule.hosts) {
        if (hostMatches(pattern, host))
            return true;
    }
    return false;
}

void SiteRuleSet::load(const QString &userFilePath, QString *error)
{
    m_rules.clear();
    QStringList problems;

    QFile builtinFile(QStringLiteral(":/site-rules.json"));
    if (builtinFile.open(QIODevice::ReadOnly)) {
        QString ignored;
        if (!loadJson(builtinFile.readAll(), true, &ignored))
            problems << ignored;
    }

    const QString userPath = userFilePath.isEmpty()
                                 ? StoragePaths::dataFile(QStringLiteral("site-rules.json"))
                                 : userFilePath;
    QFile userFile(userPath);
    if (userFile.exists()) {
        if (userFile.open(QIODevice::ReadOnly)) {
            QString reason;
            if (!loadJson(userFile.readAll(), false, &reason))
                problems << QStringLiteral("%1：%2").arg(userPath, reason);
        } else {
            problems << QStringLiteral("无法读取 %1").arg(userPath);
        }
    }

    if (error != nullptr)
        *error = problems.join(QStringLiteral("；"));
}

bool SiteRuleSet::loadJson(const QByteArray &data, bool builtin, QString *error)
{
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    if (document.isNull() || !document.isObject()) {
        if (error != nullptr)
            *error = QStringLiteral("规则文件不是合法 JSON：%1").arg(parseError.errorString());
        return false;
    }

    const QJsonArray rules = document.object().value(QStringLiteral("rules")).toArray();
    int loaded = 0;
    int skipped = 0;
    for (const QJsonValue &value : rules) {
        if (!value.isObject())
            continue;
        bool ok = false;
        SiteRule rule = ruleFromJson(value.toObject(), builtin, &ok);
        if (!ok) {
            ++skipped;
            MVP_LOG_WARNING(lcSiteRules) << "站点规则字段不全，已跳过" << rule.name;
            continue;
        }
        // 同 id 后者覆盖：用户规则因此能顶掉内置规则，不需要重编译。
        auto existing = std::find_if(m_rules.begin(), m_rules.end(),
                                     [&rule](const SiteRule &item) { return item.id == rule.id; });
        if (existing != m_rules.end()) {
            *existing = rule;
            // 用户规则覆盖内置时把规则挪到前面，保证优先命中。
            m_rules.move(static_cast<int>(std::distance(m_rules.begin(), existing)), 0);
        } else {
            m_rules.append(rule);
        }
        ++loaded;
    }

    if (error != nullptr && skipped > 0)
        *error = QStringLiteral("%1 条规则字段不全被跳过").arg(skipped);
    return loaded > 0 || rules.isEmpty();
}

const SiteRule *SiteRuleSet::match(const QUrl &pageUrl) const
{
    if (!pageUrl.isValid())
        return nullptr;
    const QString host = normalizeHost(pageUrl.host());
    for (const SiteRule &rule : m_rules) {
        if (!matchesHost(rule, host))
            continue;
        if (rule.pathPattern.isEmpty())
            return &rule;
        bool matched = false;
        templateVars(rule, pageUrl, &matched);
        if (matched)
            return &rule;
    }
    return nullptr;
}

bool SiteRuleSet::buildRequest(const SiteRule &rule, const QUrl &pageUrl, QUrl *url,
                               QByteArray *body, QHash<QString, QString> *headers)
{
    if (url == nullptr)
        return false;
    bool matched = false;
    const QHash<QString, QString> vars = templateVars(rule, pageUrl, &matched);
    if (!matched)
        return false;

    const QString rendered = ConfigMapper::renderTemplate(rule.urlTemplate, vars);
    if (rendered.trimmed().isEmpty())
        return false;
    // 站内相对接口按播放页的站点补全，规则文件因此可以只写 /api/xxx。
    QUrl request(rendered);
    if (request.isRelative())
        request = pageUrl.adjusted(QUrl::RemovePath | QUrl::RemoveQuery).resolved(request);
    if (!request.isValid() || request.scheme().isEmpty())
        return false;
    *url = request;

    if (body != nullptr)
        *body = rule.bodyTemplate.isEmpty()
                    ? QByteArray()
                    : ConfigMapper::renderTemplate(rule.bodyTemplate, vars).toUtf8();
    if (headers != nullptr)
        *headers = rule.headers;
    return true;
}

QUrl SiteRuleSet::extractMedia(const SiteRule &rule, const QByteArray &payload,
                               const QUrl &pageUrl)
{
    if (!rule.mediaPath.isEmpty()) {
        const QJsonDocument document = QJsonDocument::fromJson(payload);
        if (!document.isNull()) {
            const QJsonValue value = ConfigMapper::valueAtPath(
                document.isArray() ? QJsonValue(document.array())
                                   : QJsonValue(document.object()),
                rule.mediaPath);
            if (value.isString()) {
                const QUrl media = ConfigMapper::normalizeUrl(value.toString(), pageUrl);
                if (!media.isEmpty())
                    return media;
            }
        }
    }

    if (!rule.mediaRegex.isEmpty()) {
        const QRegularExpression expression(rule.mediaRegex);
        const QRegularExpressionMatch match =
            expression.match(QString::fromUtf8(payload));
        if (match.hasMatch()) {
            const QString captured = match.lastCapturedIndex() > 0 ? match.captured(1)
                                                                  : match.captured(0);
            const QUrl media = ConfigMapper::normalizeUrl(captured, pageUrl);
            if (!media.isEmpty())
                return media;
        }
    }
    return QUrl();
}

int SiteRuleSet::builtinCount() const
{
    return static_cast<int>(std::count_if(m_rules.cbegin(), m_rules.cend(),
                                          [](const SiteRule &rule) { return rule.builtin; }));
}

int SiteRuleSet::userCount() const
{
    return size() - builtinCount();
}

QStringList SiteRuleSet::names() const
{
    QStringList result;
    for (const SiteRule &rule : m_rules) {
        result << (rule.name.isEmpty() ? rule.id : rule.name);
    }
    return result;
}

