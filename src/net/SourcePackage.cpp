/// @file SourcePackage.cpp
/// @brief 搜索源配置包的解析、导出、合并与远端输入脱敏。
#include "net/SourcePackage.h"

#include "util/HeaderPolicy.h"
#include "util/Logging.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QSet>

Q_LOGGING_CATEGORY(lcSourcePackage, "mvp.sources.package")

namespace {

const char kPackageFormat[] = "mvp-sources";
const int kPackageVersion = 1;
/// 配置包只保存源定义，正常远小于该上限；超过按损坏/恶意输入处理。
const qint64 kMaxPackageBytes = 8 * 1024 * 1024;

/// @brief 判断 JSON 版本字段是否在当前支持范围内。
bool versionSupported(const QJsonValue &value)
{
    if (value.isUndefined() || value.isNull())
        return true;
    const int version = value.toInt(-1);
    return version >= 1 && version <= kPackageVersion;
}

} // namespace

/// @brief 解析配置包并逐源校验。
/// @param data 配置包字节，UTF-8 JSON。
/// @param package 输出包内容；成功时至少包含一个有效源。
/// @param error 失败原因，可为空。
/// @return true 表示包格式可识别且至少有一个有效源。
bool parseSourcePackage(const QByteArray &data, SourcePackage *package,
                        QString *error)
{
    if (package == nullptr) {
        if (error != nullptr)
            *error = QStringLiteral("输出参数为空");
        return false;
    }
    *package = SourcePackage();

    if (data.isEmpty()) {
        if (error != nullptr)
            *error = QStringLiteral("配置包为空");
        return false;
    }
    if (data.size() > kMaxPackageBytes) {
        if (error != nullptr)
            *error = QStringLiteral("配置包超过 8 MB，已拒绝读取");
        return false;
    }

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        if (error != nullptr) {
            *error = QStringLiteral("JSON 解析失败：%1（偏移 %2）")
                         .arg(parseError.errorString())
                         .arg(parseError.offset);
        }
        MVP_LOG_WARNING(lcSourcePackage) << "配置包 JSON 解析失败"
                                         << parseError.errorString();
        return false;
    }

    QJsonObject root;
    if (document.isArray()) {
        // 兼容手写的裸源数组：没有格式/版本声明时按当前版本读取。
        root.insert(QStringLiteral("sources"), document.array());
    } else if (document.isObject()) {
        root = document.object();
    } else {
        if (error != nullptr)
            *error = QStringLiteral("配置包根节点不是对象或数组");
        return false;
    }

    const QString format = root.value(QStringLiteral("format")).toString();
    if (!format.isEmpty() && format != QLatin1String(kPackageFormat)) {
        if (error != nullptr)
            *error = QStringLiteral("不是 MusicVideoPlayer 搜索源配置包（format=%1）")
                         .arg(format);
        return false;
    }
    if (!versionSupported(root.value(QStringLiteral("version")))) {
        if (error != nullptr)
            *error = QStringLiteral("配置包版本不受支持（version=%1）")
                         .arg(root.value(QStringLiteral("version")).toVariant().toString());
        return false;
    }

    const QJsonValue sourcesValue = root.value(QStringLiteral("sources"));
    if (!sourcesValue.isArray()) {
        if (error != nullptr)
            *error = QStringLiteral("配置包缺少 sources 数组");
        return false;
    }

    package->name = root.value(QStringLiteral("name")).toString().trimmed();
    if (package->name.isEmpty())
        package->name = QStringLiteral("搜索源配置包");
    package->exportedAt =
        QDateTime::fromString(root.value(QStringLiteral("exportedAt")).toString(),
                              Qt::ISODate);

    const QJsonArray sources = sourcesValue.toArray();
    QSet<QString> seenIds;
    for (int i = 0; i < sources.size(); ++i) {
        if (!sources.at(i).isObject()) {
            package->warnings.append(
                QStringLiteral("第 %1 项不是对象，已跳过").arg(i + 1));
            continue;
        }
        bool ok = false;
        SourceConfig config =
            sourceConfigFromJson(sources.at(i).toObject(), &ok);
        if (!ok) {
            package->warnings.append(
                QStringLiteral("第 %1 项源无效（%2），已跳过")
                    .arg(i + 1)
                    .arg(config.validationError()));
            continue;
        }
        if (seenIds.contains(config.id)) {
            package->warnings.append(
                QStringLiteral("源 id “%1”重复，已跳过后者").arg(config.id));
            continue;
        }
        seenIds.insert(config.id);
        package->sources.append(config);
    }

    if (package->sources.isEmpty()) {
        if (error != nullptr)
            *error = QStringLiteral("配置包里没有有效搜索源");
        MVP_LOG_WARNING(lcSourcePackage) << "配置包没有有效源，跳过"
                                        << package->warnings.size();
        return false;
    }

    MVP_LOG_INFO(lcSourcePackage) << "解析搜索源配置包"
                                  << package->sources.size() << "个源，跳过"
                                  << package->warnings.size();
    return true;
}

/// @brief 导出配置包。
/// @param includePlainSecrets true 时写明文 Cookie/敏感头；默认剥掉，避免
///        DPAPI 密文换机器后不可用，也避免无意分享登录凭据。
QByteArray serializeSourcePackage(const SourcePackage &package,
                                  bool includePlainSecrets)
{
    QJsonArray sources;
    for (const SourceConfig &original : package.sources) {
        SourceConfig config = original;
        if (!includePlainSecrets) {
            config.cookie.clear();
            config.headers = HeaderPolicy::withoutSensitiveHeaders(config.headers);
        }
        sources.append(sourceConfigToJson(config, includePlainSecrets));
    }

    QJsonObject root;
    root.insert(QStringLiteral("format"), QString::fromLatin1(kPackageFormat));
    root.insert(QStringLiteral("version"), kPackageVersion);
    root.insert(QStringLiteral("name"), package.name.isEmpty()
                                           ? QStringLiteral("搜索源配置包")
                                           : package.name);
    root.insert(QStringLiteral("exportedAt"),
                package.exportedAt.isValid()
                    ? package.exportedAt.toString(Qt::ISODate)
                    : QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    root.insert(QStringLiteral("count"), sources.size());
    root.insert(QStringLiteral("sources"), sources);

    MVP_LOG_INFO(lcSourcePackage) << "导出搜索源配置包"
                                  << package.sources.size() << "个源，明文凭据"
                                  << includePlainSecrets;
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

/// @brief 把导入源应用到现有列表。
/// @note 合并模式保留现有源的启用状态；替换模式清空后导入。
///       两种模式都不允许导入源覆盖同名内置源，且外部解析器源默认停用。
SourceImportResult mergeImportedSources(const QVector<SourceConfig> &existing,
                                        const QVector<SourceConfig> &incoming,
                                        SourceImportMode mode)
{
    SourceImportResult result;
    if (mode == SourceImportMode::Merge)
        result.sources = existing;

    QSet<QString> seenIncoming;
    for (const SourceConfig &original : incoming) {
        if (original.id.trimmed().isEmpty()) {
            ++result.skipped;
            result.warnings.append(QStringLiteral("忽略缺少 id 的源"));
            continue;
        }
        if (seenIncoming.contains(original.id)) {
            ++result.skipped;
            result.warnings.append(
                QStringLiteral("配置包内源 id “%1”重复，忽略后者").arg(original.id));
            continue;
        }
        seenIncoming.insert(original.id);

        SourceConfig config = original;
        if (config.kind == QLatin1String("external")) {
            config.enabled = false;
            result.warnings.append(
                QStringLiteral("外部解析器源“%1”已导入但保持停用，需手动确认后启用")
                    .arg(config.name));
        }

        if (mode == SourceImportMode::Replace) {
            result.sources.append(config);
            ++result.added;
            continue;
        }

        int index = -1;
        for (int i = 0; i < result.sources.size(); ++i) {
            if (result.sources.at(i).id == config.id) {
                index = i;
                break;
            }
        }
        if (index >= 0 && result.sources.at(index).builtin) {
            ++result.skipped;
            result.warnings.append(
                QStringLiteral("内置源“%1”由程序维护，已跳过导入配置")
                    .arg(result.sources.at(index).name));
            continue;
        }
        if (index >= 0) {
            // 更新已有自定义源时保留本机启用状态，避免一次订阅静默改变行为。
            // 外部解析器例外：新命令必须先停用，等用户重新确认后启用。
            if (config.kind != QLatin1String("external"))
                config.enabled = result.sources.at(index).enabled;
            config.builtin = result.sources.at(index).builtin;
            result.sources[index] = config;
            ++result.updated;
            continue;
        }

        result.sources.append(config);
        ++result.added;
    }

    MVP_LOG_INFO(lcSourcePackage) << "应用搜索源配置包，新增" << result.added
                                  << "更新" << result.updated << "跳过"
                                  << result.skipped;
    return result;
}

/// @brief 远端订阅包必须去掉凭据并停用外部命令。
QVector<SourceConfig> sanitizeRemoteSources(const QVector<SourceConfig> &sources,
                                            QStringList *warnings)
{
    QVector<SourceConfig> safe;
    safe.reserve(sources.size());
    for (const SourceConfig &original : sources) {
        SourceConfig config = original;
        const bool hadCookie = !config.cookie.isEmpty();
        const bool hadSensitiveHeader =
            config.headers.size() != HeaderPolicy::withoutSensitiveHeaders(config.headers).size();
        config.cookie.clear();
        config.headers = HeaderPolicy::withoutSensitiveHeaders(config.headers);
        if (hadCookie || hadSensitiveHeader) {
            const QString warning =
                QStringLiteral("订阅源“%1”携带的 Cookie/敏感请求头已移除")
                    .arg(config.name);
            if (warnings != nullptr)
                warnings->append(warning);
            MVP_LOG_WARNING(lcSourcePackage)
                << "订阅源携带凭据，已移除 Cookie/敏感头" << config.name;
        }
        if (config.kind == QLatin1String("external")) {
            config.enabled = false;
            const QString warning =
                QStringLiteral("订阅源“%1”是外部解析器，已保持停用").arg(config.name);
            if (warnings != nullptr)
                warnings->append(warning);
            MVP_LOG_WARNING(lcSourcePackage)
                << "订阅源是外部解析器，已保持停用" << config.name;
        }
        // 远端不能把源声明成“内置”来获得不可删除的保护；仍保留 provider，
        // 让内置抓取实现可正常搜索，但允许用户在源列表里删除。
        config.builtin = false;
        safe.append(config);
    }
    return safe;
}
