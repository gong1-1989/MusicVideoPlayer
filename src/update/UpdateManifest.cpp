#include "update/UpdateManifest.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QRegularExpression>

namespace {

const char kSchema[] = "mvp-update-v1";

bool setError(QString *error, const QString &message)
{
    if (error != nullptr)
        *error = message;
    return false;
}

QString normalizedSha256(const QString &text)
{
    return text.trimmed().toLower();
}

bool isSha256(const QString &text)
{
    if (text.size() != 64)
        return false;
    for (const QChar ch : text) {
        const ushort u = ch.unicode();
        const bool digit = u >= '0' && u <= '9';
        const bool lower = u >= 'a' && u <= 'f';
        if (!digit && !lower)
            return false;
    }
    return true;
}

} // namespace

bool UpdateManifest::parseVersion(const QString &text, QVersionNumber *version,
                                  QString *error)
{
    if (version == nullptr)
        return setError(error, QStringLiteral("版本号输出参数为空"));

    QString trimmed = text.trimmed();
    if (trimmed.startsWith(QLatin1Char('v')) || trimmed.startsWith(QLatin1Char('V')))
        trimmed = trimmed.mid(1);

    // QVersionNumber 遇到 "-beta" 会只取前面的数字；这里显式限制成
    // 1~3 段纯数字，防止预发布版本被误判成正式版。
    static const QRegularExpression pattern(
        QStringLiteral("^[0-9]+(?:\\.[0-9]+){0,2}$"));
    if (!pattern.match(trimmed).hasMatch()) {
        return setError(error, QStringLiteral("版本号格式无效：%1").arg(text));
    }

    const QVersionNumber parsed = QVersionNumber::fromString(trimmed);
    if (parsed.isNull())
        return setError(error, QStringLiteral("版本号格式无效：%1").arg(text));

    *version = parsed;
    return true;
}

bool UpdateManifest::isSecureUrl(const QUrl &url)
{
    return url.isValid()
        && url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0
        && !url.host().isEmpty()
        && url.userInfo().isEmpty();
}

bool UpdateManifest::parse(const QByteArray &json, QString *error)
{
    if (error != nullptr)
        error->clear();

    // 允许调用方复用同一个对象；解析失败时不能留下上一份清单的字段。
    *this = UpdateManifest();

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        return setError(error, QStringLiteral("更新清单不是合法 JSON：%1")
                                   .arg(parseError.errorString()));
    }
    if (!document.isObject())
        return setError(error, QStringLiteral("更新清单根节点必须是对象"));

    const QJsonObject root = document.object();
    schema = root.value(QStringLiteral("schema")).toString().trimmed();
    if (schema != QLatin1String(kSchema)) {
        return setError(error, QStringLiteral("更新清单 schema 不受支持：%1")
                                   .arg(schema.isEmpty() ? QStringLiteral("(空)") : schema));
    }

    channel = root.value(QStringLiteral("channel")).toString().trimmed();
    if (channel.isEmpty())
        channel = QStringLiteral("stable");

    const QString rawVersion = root.value(QStringLiteral("version")).toString();
    QVersionNumber versionNumber;
    if (!parseVersion(rawVersion, &versionNumber, error))
        return false;
    version = versionNumber.toString();

    const QString rawMinVersion = root.value(QStringLiteral("minVersion")).toString().trimmed();
    if (!rawMinVersion.isEmpty()) {
        QVersionNumber minVersionNumber;
        if (!parseVersion(rawMinVersion, &minVersionNumber, error))
            return false;
        minVersion = minVersionNumber.toString();
    } else {
        minVersion.clear();
    }

    const QString rawPublishedAt =
        root.value(QStringLiteral("publishedAt")).toString().trimmed();
    if (!rawPublishedAt.isEmpty()) {
        publishedAt = QDateTime::fromString(rawPublishedAt, Qt::ISODate);
        if (!publishedAt.isValid()) {
            return setError(error, QStringLiteral("publishedAt 不是合法 ISO 时间：%1")
                                       .arg(rawPublishedAt));
        }
    } else {
        publishedAt = QDateTime();
    }

    notes = root.value(QStringLiteral("notes")).toString().trimmed();

    if (!root.value(QStringLiteral("package")).isObject())
        return setError(error, QStringLiteral("更新清单缺少 package 对象"));
    const QJsonObject packageObject = root.value(QStringLiteral("package")).toObject();

    const QUrl packageUrl(packageObject.value(QStringLiteral("url")).toString().trimmed());
    if (!isSecureUrl(packageUrl))
        return setError(error, QStringLiteral("安装包地址必须是 HTTPS 绝对地址"));
    package.url = packageUrl;

    const QVariant rawSize = packageObject.value(QStringLiteral("size")).toVariant();
    package.size = rawSize.toLongLong();
    if (package.size <= 0)
        return setError(error, QStringLiteral("安装包 size 必须大于 0"));

    const QVariant rawInstallSize =
        packageObject.value(QStringLiteral("installSize")).toVariant();
    package.installSize = rawInstallSize.toLongLong();
    if (package.installSize < 0)
        return setError(error, QStringLiteral("安装后占用 installSize 不能为负数"));

    package.sha256 =
        normalizedSha256(packageObject.value(QStringLiteral("sha256")).toString());
    if (!isSha256(package.sha256))
        return setError(error, QStringLiteral("安装包 sha256 必须是 64 位十六进制"));

    package.format =
        packageObject.value(QStringLiteral("format")).toString().trimmed().toLower();
    if (package.format.isEmpty())
        package.format = QStringLiteral("zip");
    if (package.format != QStringLiteral("zip"))
        return setError(error, QStringLiteral("安装包 format 只支持 zip"));

    package.mirrors.clear();
    const QJsonArray mirrors = packageObject.value(QStringLiteral("mirrors")).toArray();
    for (const QJsonValue &value : mirrors) {
        if (!value.isString())
            continue;
        const QUrl mirror(value.toString().trimmed());
        // 单个镜像写错不应让整份官方清单失效；非法镜像直接忽略，
        // 下载器仍会使用 package.url 作为主地址。
        if (!isSecureUrl(mirror))
            continue;
        if (mirror == package.url || package.mirrors.contains(mirror))
            continue;
        package.mirrors.append(mirror);
    }

    return true;
}

bool UpdateManifest::isNewerThan(const QString &currentVersion, QString *error) const
{
    QVersionNumber current;
    if (!parseVersion(currentVersion, &current, error))
        return false;

    QVersionNumber available;
    if (!parseVersion(version, &available, error))
        return false;

    return QVersionNumber::compare(available, current) > 0;
}

QList<QUrl> UpdateManifest::downloadUrls() const
{
    QList<QUrl> urls;
    if (package.url.isValid())
        urls.append(package.url);
    for (const QUrl &mirror : package.mirrors) {
        if (mirror.isValid() && !urls.contains(mirror))
            urls.append(mirror);
    }
    return urls;
}

bool UpdateManifest::sameReleaseAs(const UpdateManifest &other) const
{
    return version == other.version
        && package.size == other.package.size
        && package.sha256 == other.package.sha256;
}
