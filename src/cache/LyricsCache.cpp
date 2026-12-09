/// @file LyricsCache.cpp
/// @brief 在线歌词正文与旁车元数据的磁盘缓存实现。
#include "cache/LyricsCache.h"

#include "cache/MediaCache.h"
#include "util/Logging.h"
#include "util/NetworkAddressPolicy.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>
#include <QStringList>
#include <QUrl>

Q_LOGGING_CATEGORY(lcLyricsCache, "mvp.cache.lyrics")

namespace {

constexpr int kLyricsMetaVersion = 1;

/// @brief 歌词缓存的唯一身份：媒体缓存身份 + 歌词地址。
QString lyricIdentity(const MediaItem &item)
{
    const QUrl lyricUrl = item.lyricUrl;
    return MediaCache::cacheIdentity(item) + QStringLiteral("#lyric:")
           + lyricUrl.toString();
}

/// @brief 生成第 index 个候选正文路径；index 0 用基础名，之后追加 “ (n)”。
QString candidatePath(const MediaItem &item, int index)
{
    const QString base = MediaCache::entryBaseName(item);
    const QString name = index <= 0
                             ? base
                             : base + QStringLiteral(" (%1)").arg(index + 1);
    return LyricsCache::rootDir() + QLatin1Char('/') + name;
}

/// @brief 读取旁车 JSON 的版本与 identity。
/// @param path 正文路径（函数自动加 .json）。
/// @param identity 输出 identity，可为空。
/// @return 文件可读、版本匹配且 identity 解析成功返回 true。
bool readMetaIdentity(const QString &path, QString *identity)
{
    QFile file(path + QStringLiteral(".json"));
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    if (object.value(QStringLiteral("version")).toInt() != kLyricsMetaVersion)
        return false;
    if (identity != nullptr)
        *identity = object.value(QStringLiteral("identity")).toString();
    return true;
}

/// @brief 同一条目在 1000 个候选位都被占用时使用的短哈希兜底路径。
QString hashedPath(const MediaItem &item)
{
    const QString identity = lyricIdentity(item);
    const QString digest =
        QCryptographicHash::hash(identity.toUtf8(), QCryptographicHash::Sha256)
            .toHex()
            .left(8);
    return LyricsCache::rootDir() + QLatin1Char('/') + MediaCache::entryBaseName(item)
           + QStringLiteral("__") + digest;
}

/// @brief 歌词缓存目录的现有文件名集合：一次列举替代上千次候选位探测。
/// @note 旧实现给 1001 个候选位各做两次 QFileInfo，删一条没有歌词缓存的
///       条目就是两千次系统调用；批量删条目、每首歌开始时读取歌词都走这条
///       路径，正是“删十来条卡五秒”的主要来源。
QSet<QString> lyricEntryNames()
{
    const QStringList names = QDir(LyricsCache::rootDir())
                                  .entryList(QDir::AllEntries | QDir::NoDotAndDotDot,
                                             QDir::Name);
    QSet<QString> set;
    set.reserve(names.size());
    for (const QString &name : names)
        set.insert(name);
    return set;
}

/// 找当前条目实际占用的歌词正文。创建候选和读取现有必须分开：
/// 创建时遇到“无正文无 JSON”的空位就停，读取时只有身份匹配才算命中。
QString existingPath(const MediaItem &item)
{
    if (!LyricsCache::isEligible(item))
        return QString();
    const QString identity = lyricIdentity(item);
    const QString base = MediaCache::entryBaseName(item);
    // 只列举一次歌词目录，用名字集合判断候选位是否存在；不再为每个候选位
    // 做两次 stat（1000 个候选 × 2 次探测，一条就是两千次系统调用）。
    const QSet<QString> names = lyricEntryNames();
    for (int index = 0; index < 1000; ++index) {
        const QString name = index <= 0
                                 ? base
                                 : base + QStringLiteral(" (%1)").arg(index + 1);
        if (!names.contains(name))
            continue;
        const QString path = LyricsCache::rootDir() + QLatin1Char('/') + name;
        const QFileInfo dataInfo(path);
        if (!dataInfo.exists() || !dataInfo.isFile())
            continue;
        QString storedIdentity;
        if (readMetaIdentity(path, &storedIdentity) && storedIdentity == identity)
            return path;
    }
    // 候选位全被占用时 store() 会写短哈希兜底路径；读取和删除也必须能
    // 认出它，否则正文写进去后永远 load() 不到，删除条目也清不掉。
    const QString fallback = hashedPath(item);
    if (QFileInfo(fallback).isFile()) {
        QString storedIdentity;
        if (readMetaIdentity(fallback, &storedIdentity) && storedIdentity == identity)
            return fallback;
    }
    return QString();
}

/// @brief 为当前条目挑选可写候选路径。
/// @return 空槽位或同身份已有槽位；全部候选被占时用短哈希兜底。
/// @note 有正文但缺 JSON 的残片不复用、不覆盖，换下一个名字。
QString writablePath(const MediaItem &item)
{
    const QString root = LyricsCache::rootDir();
    const QString identity = lyricIdentity(item);
    for (int index = 0; index < 1000; ++index) {
        const QString path = candidatePath(item, index);
        const QFileInfo dataInfo(path);
        const QFileInfo metaInfo(path + QStringLiteral(".json"));
        if (dataInfo.exists() && !dataInfo.isFile())
            continue;
        if (metaInfo.exists()) {
            QString storedIdentity;
            if (readMetaIdentity(path, &storedIdentity) && storedIdentity == identity)
                return path;
            continue;
        }
        if (dataInfo.exists()) {
            // 有正文但缺 JSON：可能是别的条目残留，换下一个名字，绝不覆盖。
            continue;
        }
        return path;
    }
    MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存候选位已用尽，使用短哈希兜底" << item.displayName();
    return hashedPath(item);
}

/// @brief 写入旁车 JSON，记录版本、identity、来源、格式与大小。
/// @return 写入并 commit 成功返回 true；短写时 cancel，避免截断 JSON。
bool writeMeta(const QString &path, const MediaItem &item, const QByteArray &payload)
{
    QJsonObject object;
    object.insert(QStringLiteral("version"), kLyricsMetaVersion);
    object.insert(QStringLiteral("identity"), lyricIdentity(item));
    object.insert(QStringLiteral("url"), item.lyricUrl.toString());
    object.insert(QStringLiteral("extension"),
                  payload.trimmed().startsWith('{') ? QStringLiteral(".json")
                                                    : QStringLiteral(".lrc"));
    object.insert(QStringLiteral("total"), payload.size());
    object.insert(QStringLiteral("updatedAt"),
                  static_cast<double>(QDateTime::currentMSecsSinceEpoch()));

    QSaveFile file(path + QStringLiteral(".json"));
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcLyricsCache) << "歌词旁车文件无法写入" << path;
        return false;
    }
    const QByteArray payloadBytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (file.write(payloadBytes) != payloadBytes.size()) {
        // 和播放缓存旁车一样：短写时不能 commit 截断的 JSON，否则下次
        // 读不出 identity，已写入的歌词正文会变成无法回收的孤儿。
        file.cancelWriting();
        MVP_LOG_WARNING(lcLyricsCache) << "歌词旁车写入不完整，已取消提交" << path;
        return false;
    }
    if (!file.commit()) {
        MVP_LOG_WARNING(lcLyricsCache) << "歌词旁车提交失败" << path;
        return false;
    }
    return true;
}

} // namespace

namespace LyricsCache {

/// @brief 返回歌词缓存根目录（与播放缓存同级）。
QString rootDir()
{
    const QString dataDir = QFileInfo(MediaCache::rootDir()).absolutePath();
    return QDir::cleanPath(dataDir + QStringLiteral("/lyrics-cache"));
}

/// @brief 判断条目是否适合写歌词缓存。
/// @return 仅在线音乐且歌词地址为绝对 http(s) 时返回 true。
bool isEligible(const MediaItem &item)
{
    if (item.type != MediaType::Music || !item.online)
        return false;
    const QUrl url = item.lyricUrl;
    if (url.isRelative())
        return false;
    return NetworkAddressPolicy::isHttpMediaUrl(url);
}

/// @brief 读取当前条目的歌词正文。
/// @param payload 输出正文；可为空。
/// @return 命中且正文非空返回 true。
bool load(const MediaItem &item, QByteArray *payload)
{
    if (payload == nullptr)
        return false;
    const QString path = existingPath(item);
    if (path.isEmpty())
        return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    *payload = file.readAll();
    return !payload->isEmpty();
}

/// @brief 原子写入歌词正文及旁车元数据。
/// @return 正文和旁车都成功返回 true；旁车失败时回收正文与旧 JSON。
/// @note 正文已落盘但旁车失败会留下孤儿，必须一并删除，避免后续候选位被
///       误判为可用而 load() 打不开正文。
bool store(const MediaItem &item, const QByteArray &payload)
{
    if (!isEligible(item) || payload.isEmpty())
        return false;
    if (!QDir().mkpath(rootDir())) {
        MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存目录创建失败" << rootDir();
        return false;
    }

    const QString path = writablePath(item);
    if (path.isEmpty())
        return false;

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存正文无法写入" << path;
        return false;
    }
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存正文写入不完整" << path;
        return false;
    }
    if (!file.commit()) {
        MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存正文提交失败" << path;
        return false;
    }

    if (!writeMeta(path, item, payload)) {
        // 正文已写、旁车失败会留下“有正文无 JSON”的孤儿；直接回收，下次重试。
        // 该路径原来的正文已被 QSaveFile 原子替换，旧 JSON 无论属于谁都已经
        // 失效，必须一并删掉；否则下一次 writablePath() 会把它当可用槽位，
        // load() 却打不开正文。
        QFile::remove(path);
        QFile::remove(path + QStringLiteral(".json"));
        MVP_LOG_WARNING(lcLyricsCache) << "歌词旁车写入失败，已回收正文" << path;
        return false;
    }
    MVP_LOG_INFO(lcLyricsCache) << "歌词缓存写入完成" << item.displayName() << payload.size()
                                << path;
    return true;
}

/// @brief 删除条目在全部候选位上的正文与旁车。
/// @return 全部删除成功返回 true；正文删不掉时保留 JSON 供重试。
/// @note 同一条目可能散落在基础名、“(2)”等多个候选位；缺 JSON 的孤儿
///       也要清理，否则会永久占位并把后续写入推到更后面的序号。
bool removeForItem(const MediaItem &item)
{
    if (!LyricsCache::isEligible(item))
        return true;

    MVP_LOG_INFO(lcLyricsCache) << "开始清理条目歌词缓存" << item.displayName();
    // 同一条目可能散落在基础名、"(2)"、"(3)" 等多个候选位；
    // 其中“有正文但没有 JSON”的孤儿文件无法通过 existingPath() 定位，
    // 删除条目时必须一并清理，否则会永久占位并把后续写入推到更后面的序号。
    const QString identity = lyricIdentity(item);
    const QString base = MediaCache::entryBaseName(item);
    bool ok = true;
    // 一次列举歌词目录，用名字集合判断候选位是否存在：旧实现给 1001 个候选
    // 位各做两次存在性探测，删一条没有歌词缓存的条目就是两千次系统调用。
    const QSet<QString> names = lyricEntryNames();
    QStringList paths;
    paths.reserve(1001);
    for (int index = 0; index < 1000; ++index) {
        const QString name = index <= 0
                                 ? base
                                 : base + QStringLiteral(" (%1)").arg(index + 1);
        if (!names.contains(name) && !names.contains(name + QStringLiteral(".json")))
            continue;
        paths.append(LyricsCache::rootDir() + QLatin1Char('/') + name);
    }
    // 短哈希兜底路径不在候选序列里，但 store() 可能把正文写进去；
    // 不把它列进删除范围就会留下永远无法命中的孤儿。
    const QString hashed = hashedPath(item);
    if (names.contains(QFileInfo(hashed).fileName())
        || names.contains(QFileInfo(hashed).fileName() + QStringLiteral(".json")))
        paths.append(hashed);
    for (const QString &path : paths) {
        const bool bodyExists = QFileInfo::exists(path);
        const QString meta = path + QStringLiteral(".json");
        const bool metaExists = QFileInfo::exists(meta);
        if (!bodyExists && !metaExists)
            continue;

        QString storedIdentity;
        const bool metaUsable = metaExists && readMetaIdentity(path, &storedIdentity);
        if (!metaUsable || storedIdentity != identity) {
            // 缺 JSON 或 JSON 已损坏的正文不可复用，属于孤儿，直接回收。
            // 身份不同且元数据可读的正文属于同名其它条目，保留。
            if (metaUsable)
                continue;
        }

        if (bodyExists)
            ok = QFile::remove(path) && ok;
        // 正文删除失败时保留 JSON，和播放缓存一样让调用方可以重试。
        if (QFileInfo::exists(path)) {
            MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存正文删除失败" << path;
            return false;
        }
        if (QFileInfo::exists(meta))
            ok = QFile::remove(meta) && ok;
    }
    if (!ok)
        MVP_LOG_WARNING(lcLyricsCache) << "歌词缓存清理不完整" << item.displayName();
    return ok;
}

} // namespace LyricsCache
