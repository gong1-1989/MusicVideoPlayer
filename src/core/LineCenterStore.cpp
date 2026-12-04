/// @file LineCenterStore.cpp
/// @brief 线路中心的最小持久化实现：线路首字节延迟、最近失败、手动锁定。
#include "core/LineCenterStore.h"

#include "storage/StoragePaths.h"
#include "util/Logging.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>
#include <QStringList>

#include <limits>

Q_LOGGING_CATEGORY(lcLineCenter, "mvp.linecenter")

namespace {

constexpr int kMaxLines = 200;
constexpr int kMaxLocks = 300;
constexpr int kMaxErrorLength = 160;

QString filePath()
{
    return StoragePaths::dataFile(QStringLiteral("line-center.json"));
}

QJsonObject loadRoot()
{
    QFile file(filePath());
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly)) {
        // 文件存在但读不了，说明权限/占用或磁盘异常；不能和“还没记录过”
        // 混为一谈，否则用户线路数据丢失时日志里没有任何线索。
        MVP_LOG_WARNING(lcLineCenter) << "线路记录无法读取" << filePath()
                                      << file.errorString();
        return {};
    }

    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        MVP_LOG_WARNING(lcLineCenter) << "线路记录解析失败" << error.errorString();
        return {};
    }
    return doc.object();
}

bool saveRoot(const QJsonObject &root)
{
    if (!QDir().mkpath(StoragePaths::dataDir())) {
        MVP_LOG_WARNING(lcLineCenter) << "无法创建数据目录" << StoragePaths::dataDir();
        return false;
    }

    QSaveFile file(filePath());
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcLineCenter) << "线路记录无法写入" << file.errorString();
        return false;
    }
    const QByteArray payload = QJsonDocument(root).toJson(QJsonDocument::Compact);
    if (file.write(payload) != payload.size()) {
        // 与缓存旁车一致：短写立即取消，避免提交截断的 JSON。
        file.cancelWriting();
        MVP_LOG_WARNING(lcLineCenter) << "线路记录写入不完整，已取消提交";
        return false;
    }
    if (!file.commit()) {
        MVP_LOG_WARNING(lcLineCenter) << "线路记录提交失败" << file.errorString();
        return false;
    }
    return true;
}

/// 只保留最近活跃的线路记录，避免用户长期浏览不同站点后 JSON 无限增长。
void trimLines(QJsonObject *lines)
{
    while (lines->size() > kMaxLines) {
        QString oldestKey;
        qint64 oldestAt = std::numeric_limits<qint64>::max();
        for (auto it = lines->constBegin(); it != lines->constEnd(); ++it) {
            const QJsonObject entry = it.value().toObject();
            const qint64 activeAt = qMax(
                static_cast<qint64>(entry.value(QStringLiteral("successAt")).toDouble()),
                static_cast<qint64>(entry.value(QStringLiteral("failureAt")).toDouble()));
            if (oldestKey.isEmpty() || activeAt < oldestAt) {
                oldestKey = it.key();
                oldestAt = activeAt;
            }
        }
        if (oldestKey.isEmpty())
            return;
        lines->remove(oldestKey);
    }
}

void trimLocks(QJsonObject *locks)
{
    while (locks->size() > kMaxLocks) {
        const QStringList keys = locks->keys();
        if (keys.isEmpty())
            return;
        locks->remove(keys.first());
    }
}

QString compactError(QString error)
{
    error = error.simplified();
    if (error.size() > kMaxErrorLength)
        error = error.left(kMaxErrorLength) + QStringLiteral("…");
    return error;
}

} // namespace

QString LineCenterStore::lineKey(const QUrl &url)
{
    if (!url.isValid() || url.isEmpty())
        return QString();

    QUrl bare = url;
    // 签名直链每次搜索都会变；线路身份只保留稳定部分。
    bare.setQuery(QString());
    bare.setFragment(QString());
    bare.setUserInfo(QString());
    // 显式 80/443 与省略端口是同一线路，统一成省略形式。
    if ((bare.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0
         && bare.port() == 80)
        || (bare.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0
            && bare.port() == 443)) {
        bare.setPort(-1);
    }
    return bare.toString(QUrl::FullyEncoded);
}

QVector<QUrl> LineCenterStore::candidateLines(const MediaItem &item)
{
    QVector<QUrl> result;
    QSet<QString> seen;
    for (const QUrl &candidate : playbackCandidateUrls(item)) {
        const QString key = lineKey(candidate);
        if (key.isEmpty() || seen.contains(key))
            continue;
        seen.insert(key);
        result.append(candidate);
    }
    return result;
}

LineCenterStore::LineState LineCenterStore::stateFor(const QUrl &url)
{
    const QString key = lineKey(url);
    if (key.isEmpty())
        return {};

    const QJsonObject root = loadRoot();
    const QJsonObject entry = root.value(QStringLiteral("lines")).toObject()
                                  .value(key).toObject();
    if (entry.isEmpty())
        return {};

    LineState state;
    state.latencyMs = static_cast<qint64>(
        entry.value(QStringLiteral("latencyMs")).toDouble(-1));
    state.lastSuccessAtMs = static_cast<qint64>(
        entry.value(QStringLiteral("successAt")).toDouble(0));
    state.lastFailureAtMs = static_cast<qint64>(
        entry.value(QStringLiteral("failureAt")).toDouble(0));
    state.lastError = entry.value(QStringLiteral("error")).toString();
    return state;
}

bool LineCenterStore::recordProbe(const QUrl &url, bool success, qint64 latencyMs,
                                  const QString &error)
{
    const QString key = lineKey(url);
    if (key.isEmpty())
        return false;

    QJsonObject root = loadRoot();
    QJsonObject lines = root.value(QStringLiteral("lines")).toObject();
    QJsonObject entry = lines.value(key).toObject();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    if (success) {
        entry.insert(QStringLiteral("latencyMs"),
                     static_cast<double>(qMax<qint64>(0, latencyMs)));
        entry.insert(QStringLiteral("successAt"), static_cast<double>(now));
        entry.insert(QStringLiteral("failureAt"),
                     entry.value(QStringLiteral("failureAt")).toDouble(0));
        entry.insert(QStringLiteral("error"), QString());
    } else {
        entry.insert(QStringLiteral("latencyMs"), -1.0);
        entry.insert(QStringLiteral("successAt"),
                     entry.value(QStringLiteral("successAt")).toDouble(0));
        entry.insert(QStringLiteral("failureAt"), static_cast<double>(now));
        entry.insert(QStringLiteral("error"), compactError(error));
    }
    lines.insert(key, entry);
    trimLines(&lines);
    root.insert(QStringLiteral("lines"), lines);
    return saveRoot(root);
}

QString LineCenterStore::lockedLineKeyForItem(const MediaItem &item)
{
    const QString identity = mediaIdentity(item);
    if (identity.isEmpty())
        return QString();
    const QJsonObject locks =
        loadRoot().value(QStringLiteral("locks")).toObject();
    return locks.value(identity).toString();
}

bool LineCenterStore::setLockedLineKeyForItem(const MediaItem &item, const QString &key)
{
    const QString identity = mediaIdentity(item);
    if (identity.isEmpty())
        return false;

    QJsonObject root = loadRoot();
    QJsonObject locks = root.value(QStringLiteral("locks")).toObject();
    if (key.isEmpty())
        locks.remove(identity);
    else
        locks.insert(identity, key);
    trimLocks(&locks);
    root.insert(QStringLiteral("locks"), locks);
    return saveRoot(root);
}
