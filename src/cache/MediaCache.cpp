/// @file MediaCache.cpp
/// @brief 播放缓存的条目布局、身份计算、旁车元数据与删除/迁移逻辑。
#include "cache/MediaCache.h"
#include "core/FileNameUtils.h"

#include "storage/StoragePaths.h"
#include "util/Logging.h"
#include "util/MediaExtensions.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QMutex>
#include <QMutexLocker>
#include <QPair>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStringList>
#include <QUrlQuery>

#include <algorithm>

Q_LOGGING_CATEGORY(lcMediaCache, "mvp.cache.media")

namespace {
constexpr int kMetaVersion = 2;

/// @brief 把标题压成只含字母和数字的稳定键片段。
/// @note 全角/半角、大小写、空格、`·`、`：` 等写法差异不能影响缓存归属；
///       中文汉字属于字母，会原样保留。
QString compactCacheToken(const QString &text)
{
    const QString normalized = text.normalized(QString::NormalizationForm_KC);
    QString compact;
    compact.reserve(normalized.size());
    for (const QChar ch : normalized) {
        if (ch.isLetterOrNumber())
            compact.append(ch.toCaseFolded());
    }
    return compact;
}

/// @brief 从影视标题里拆出剧名与集号，供跨线路复用同一缓存目录。
/// @return first 为规范化剧名，second 为规范化集号；没有“第 N 集/话”时
///         second 为空，调用方退回完整标题。
QPair<QString, QString> splitVideoSeriesEpisode(const MediaItem &item)
{
    static const QRegularExpression episodePattern(
        QStringLiteral("第\\s*([0-9零〇一二三四五六七八九十百千万]+)\\s*[集话話回期]"));
    const QString title = item.title.trimmed();
    const QRegularExpressionMatch match = episodePattern.match(title);
    QString series = item.collectionTitle.trimmed();
    if (series.isEmpty()) {
        series = match.hasMatch() ? title.left(match.capturedStart()).trimmed() : title;
    }
    if (series.isEmpty())
        series = title;
    const QString episode = match.hasMatch()
        ? QStringLiteral("ep") + compactCacheToken(match.captured(1))
        : QString();
    return {compactCacheToken(series), episode};
}

/// @brief 从旧 identity 里尽量还原标题，兼容升级前没有 cacheKey 的缓存。
QString identityTitle(const QString &identity)
{
    if (identity.startsWith(QLatin1String("web:"))) {
        const int separator = identity.lastIndexOf(QLatin1Char('#'));
        return separator > 0 ? identity.mid(separator + 1) : QString();
    }
    if (identity.startsWith(QLatin1String("url:"))) {
        const QStringList parts = identity.split(QLatin1Char('#'));
        if (parts.size() >= 3)
            return parts.at(2);
    }
    return QString();
}

/// 当前播放器正在读取的缓存正文。下载完成后的后台清理与播放并行时，
/// 仅靠 Windows 共享占用判断不够：播放器可能刚好在两次读取之间关闭句柄，
/// 删除成功后再次读取会走到已消失的文件。这里在删除入口直接拒绝。
QMutex g_activePlaybackMutex;
QString g_activePlaybackPath;
/// 后台 HLS 构建器正在写入的缓存正文。HLS 播放时播放器读的是代理流，
/// media-cache 正文由构建器逐片写成、合并前没有正文文件；播放侧的
/// activePlaybackPath 对这类目录是空的，必须单独登记。
QString g_activeCacheBuildPath;

/// @brief 从 URL 路径、查询串文件名或 Content-Type 推断安全扩展名。
/// @param url 媒体地址。
/// @param contentType 响应 Content-Type，可为空。
/// @return 带点的扩展名；无法识别时返回 ".bin"。
/// @note 只接受已知媒体后缀，避免把任意路径后缀直接拼到磁盘文件名上。
QString safeExtensionFromUrl(const QUrl &url, const QByteArray &contentType = QByteArray())
{
    QString suffix = QFileInfo(url.path()).suffix().toLower();
    if (!MediaExtensions::isCacheSafeSuffix(suffix)) {
        // 网易云这类外链把真实文件名放在查询串里：
        // `.../outer/url?id=123.mp3`。只按 path 取后缀会得到 "url"。
        const QUrlQuery query(url);
        for (const auto &pair : query.queryItems(QUrl::FullyDecoded)) {
            const QString candidate = QFileInfo(pair.second).suffix().toLower();
            if (MediaExtensions::isCacheSafeSuffix(candidate)) {
                suffix = candidate;
                break;
            }
        }
    }
    if (!MediaExtensions::isCacheSafeSuffix(suffix) && !contentType.isEmpty()) {
        // CDN 经常给无后缀签名地址；Content-Type 是最后一道可靠线索。
        const QString type = QString::fromLatin1(contentType).toLower();
        if (type.contains(QStringLiteral("mpeg")) && type.contains(QStringLiteral("audio")))
            suffix = QStringLiteral("mp3");
        else if (type.contains(QStringLiteral("audio/mp4")))
            suffix = QStringLiteral("m4a");
        else if (type.contains(QStringLiteral("flac")))
            suffix = QStringLiteral("flac");
        else if (type.contains(QStringLiteral("wav")))
            suffix = QStringLiteral("wav");
        else if (type.contains(QStringLiteral("ogg")))
            suffix = QStringLiteral("ogg");
        else if (type.contains(QStringLiteral("webm")))
            suffix = QStringLiteral("webm");
        else if (type.contains(QStringLiteral("flv")))
            suffix = QStringLiteral("flv");
        else if (type.contains(QStringLiteral("mp2t")))
            suffix = QStringLiteral("ts");
        else if (type.contains(QStringLiteral("video/mp4")) || type.contains(QStringLiteral("m4v")))
            suffix = QStringLiteral("mp4");
        else if (type.contains(QStringLiteral("quicktime")))
            suffix = QStringLiteral("mov");
    }
    if (!MediaExtensions::isCacheSafeSuffix(suffix))
        suffix = QStringLiteral("bin");
    return QLatin1Char('.') + suffix;
}

/// @brief 生成可安全用作单级文件/目录名的条目名。
QString safeEntryName(const QString &raw, MediaType type)
{
    return FileNameUtils::sanitizeComponent(
        raw, type == MediaType::Video ? QStringLiteral("影视") : QStringLiteral("音乐"), 120);
}

/// @brief 从直链查询串中选出真正的媒体 id 参数。
/// @note 不能直接取第一个以 "id" 结尾的键：`uid`、`user_id`、`paid`、`valid`
///       也满足 endsWith("id")。先命中这类账号/状态参数，会让同一用户下不同曲目
///       得到同一个缓存身份，最终复用错误缓存。先按常见媒体 id 名精确匹配，
///       找不到时才退回原来的“第一个 *id”规则以保持旧身份稳定。
QString stableMediaId(const QUrl &url)
{
    const QList<QPair<QString, QString>> items =
        QUrlQuery(url).queryItems(QUrl::FullyDecoded);
    static const QStringList preferred = {
        QStringLiteral("id"),
        QStringLiteral("mediaid"),
        QStringLiteral("itemid"),
        QStringLiteral("trackid"),
        QStringLiteral("songid"),
        QStringLiteral("musicid"),
        QStringLiteral("videoid"),
        QStringLiteral("vid"),
        QStringLiteral("aid"),
        QStringLiteral("avid"),
        QStringLiteral("bvid"),
        QStringLiteral("cid"),
        QStringLiteral("epid"),
        QStringLiteral("sid"),
    };
    for (const QString &key : preferred) {
        for (const auto &item : items) {
            if (item.first.compare(key, Qt::CaseInsensitive) == 0)
                return item.second;
        }
    }
    for (const auto &item : items) {
        if (item.first.toLower().endsWith(QStringLiteral("id")))
            return item.second;
    }
    return QString();
}

/// @brief 对 mediaIdentity() 做 SHA-256 并截取前 length 位十六进制。
QString identityDigest(const MediaItem &item, int length)
{
    return QCryptographicHash::hash(mediaIdentity(item).toUtf8(), QCryptographicHash::Sha256)
        .toHex()
        .left(length);
}

/// 第一轮缓存按“去掉整个查询串”的 mediaIdentity 算哈希。mediaIdentity 后来
/// 改为保留 `id` 等稳定参数后，老版本留下的 `<hash>/media.*` 目录会换个哈希，
/// 升级用户就会看不到已经下好的缓存。这里保留旧口径用于兼容查找与清理。
/// @brief 计算旧版缓存目录口径的身份摘要（去掉整个查询串与片段）。
QString legacyIdentityDigest(const MediaItem &item, int length)
{
    MediaItem legacy = item;
    legacy.url.setQuery(QString());
    legacy.url.setFragment(QString());
    return QCryptographicHash::hash(mediaIdentity(legacy).toUtf8(),
                                    QCryptographicHash::Sha256)
        .toHex()
        .left(length);
}

/// 旧目录按“去掉整个查询串”的身份做哈希，`outer/url?id=1` 和
/// `outer/url?id=2` 会共用同一个旧目录。旧 `meta.json` 可能只存了不带
/// 查询串的地址，无法区分曲目；此时按稳定查询参数比较并拒绝收养，
/// 宁可少迁移一首，也不能把 A 歌的缓存搬给 B 歌。
/// @brief 尝试把旧版 `<hash>/media.*` 缓存迁移到当前条目布局。
/// @param item 目标媒体条目。
/// @return 迁移成功（或无需迁移）返回 true；身份无法确认、搬迁或写旁车失败返回 false。
/// @note 旧版 meta 可能只存去掉查询串的地址，无法区分同名曲目时拒绝收养，
///       宁可少迁移一首，也不能把 A 歌的缓存搬给 B 歌。
bool adoptLegacyCache(const MediaItem &item)
{
    if (!MediaCache::isCacheable(item))
        return false;
    const QString newPath = MediaCache::filePathForItem(item);
    if (QFileInfo::exists(newPath) || QFileInfo::exists(MediaCache::metaPathForFile(newPath)))
        return false;

    QString legacyDir;
    for (const QString &digest : {identityDigest(item, 32), legacyIdentityDigest(item, 32)}) {
        const QString candidate = MediaCache::rootDir() + QLatin1Char('/') + digest;
        if (QDir(candidate).exists()) {
            legacyDir = candidate;
            break;
        }
    }
    if (legacyDir.isEmpty())
        return false;
    MVP_LOG_INFO(lcMediaCache) << "发现旧版缓存目录，尝试迁移" << legacyDir
                               << item.displayName();
    QDir dir(legacyDir);

    QFile meta(dir.filePath(QStringLiteral("meta.json")));
    if (!meta.open(QIODevice::ReadOnly)) {
        MVP_LOG_WARNING(lcMediaCache) << "旧版缓存元数据无法读取，放弃迁移" << legacyDir;
        return false;
    }
    const QJsonObject object = QJsonDocument::fromJson(meta.readAll()).object();
    meta.close();
    if (object.value(QStringLiteral("version")).toInt() != 1) {
        MVP_LOG_WARNING(lcMediaCache) << "旧版缓存版本号不匹配，放弃迁移" << legacyDir;
        return false;
    }

    const QUrl oldUrl(QUrl(object.value(QStringLiteral("url")).toString()));
    const QUrl preferred = preferredPlaybackUrl(item);
    if (!oldUrl.isValid()
        || identityUrlWithoutVolatileQuery(oldUrl) != identityUrlWithoutVolatileQuery(preferred)) {
        MVP_LOG_WARNING(lcMediaCache) << "旧版缓存地址身份不一致，拒绝迁移" << legacyDir;
        return false;
    }
    const qint64 total =
        static_cast<qint64>(object.value(QStringLiteral("total")).toDouble(-1));
    const bool complete = object.value(QStringLiteral("complete")).toBool();
    const QByteArray contentType =
        object.value(QStringLiteral("contentType")).toString().toLatin1();

    QString legacyData;
    const QFileInfoList files =
        dir.entryInfoList(QStringList{QStringLiteral("media.*")}, QDir::Files);
    for (const QFileInfo &info : files) {
        legacyData = info.absoluteFilePath();
        break;
    }
    if (legacyData.isEmpty())
        return false;

    if (!QDir().mkpath(QFileInfo(newPath).absolutePath())) {
        MVP_LOG_WARNING(lcMediaCache) << "旧版缓存目标目录创建失败" << newPath;
        return false;
    }
    if (!QFile::rename(legacyData, newPath)) {
        if (!QFile::copy(legacyData, newPath)) {
            MVP_LOG_WARNING(lcMediaCache) << "旧版缓存正文搬迁失败" << legacyData << newPath;
            return false;
        }
        QFile::remove(legacyData);
    }
    if (!MediaCache::writeState(newPath, MediaCache::cacheIdentity(item),
                                preferredPlaybackUrl(item), contentType, total, complete,
                                QString(), MediaCache::videoCacheKey(item))) {
        // 不允许出现“正文搬走了、旁车没写成”的半套状态；搬回去让下次再试。
        QFile::rename(newPath, legacyData);
        MVP_LOG_WARNING(lcMediaCache) << "旧版缓存旁车写入失败，已回滚正文" << newPath;
        return false;
    }
    dir.removeRecursively();
    MVP_LOG_INFO(lcMediaCache) << "旧版缓存迁移完成" << newPath;
    return true;
}

/// @brief 生成同名冲突时的候选名：第二个起追加 " (2)"、" (3)"…
QString candidateName(const QString &base, int index)
{
    return index <= 0 ? base : base + QStringLiteral(" (%1)").arg(index + 1);
}

/// @brief 缓存根下现有条目名集合：一次目录列举替代上千次“候选位是否存在”探测。
/// @note 删除/解析要为每条候选位判断是否存在与旁车，旧实现每个候选位两次
///       QFileInfo，删一条根本没有缓存的条目也要跑 2000 次系统调用；批量删
///       十来个条目叠加就是数万次 stat，界面直接停住五秒以上。列举一次几百个
///       名字的代价远低于逐位探测，且结果对整次操作一致。
QSet<QString> rootEntryNames(const QString &root)
{
    const QStringList names =
        QDir(root).entryList(QDir::AllEntries | QDir::NoDotAndDotDot, QDir::Name);
    QSet<QString> set;
    set.reserve(names.size());
    for (const QString &name : names)
        set.insert(name);
    return set;
}

/// @brief 旁车元数据是否是一份完整缓存。
/// @note 只有“身份相同 + 已完整”才允许走候选 0 快路径：同一条目可能存在
///       多份副本，其中一份还是半成品，绕过稳定键扫描会挑到半成品重下。
bool completeStateMatches(const QString &bodyPath, const QString &identity,
                          const QString &cacheKey)
{
    MediaCache::State state;
    if (!MediaCache::readState(bodyPath, &state) || !state.complete)
        return false;
    if (state.identity == identity)
        return true;
    return !cacheKey.isEmpty() && state.cacheKey == cacheKey;
}

/// @brief 在已有目录里按稳定缓存键查找，返回命中目录的正文路径。
/// @note 同一集换播放页后标题/候选目录名也可能变，单靠“当前标题”的候选
///       序列找不到旧目录，会误建 " (2)"。这里按稳定键扫一层目录兜底。
QString pathByStableKey(const QString &root, const QString &cacheKey)
{
    if (cacheKey.isEmpty())
        return QString();
    const QDir dir(root);
    const QStringList names =
        dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    QString fallback;
    for (const QString &name : names) {
        const QString folder = root + QLatin1Char('/') + name;
        const QString body = folder + QStringLiteral("/media");
        MediaCache::State state;
        if (MediaCache::readState(body, &state) && state.cacheKey == cacheKey) {
            // 已有重复时优先完整缓存，避免命中另一份半成品后重新下载。
            if (state.complete)
                return body;
            if (fallback.isEmpty())
                fallback = body;
            continue;
        }
        if (fallback.isEmpty() && MediaCache::readPartialCacheKey(body) == cacheKey)
            fallback = body;
    }
    return fallback;
}

/// @brief 计算条目的缓存正文路径。
///       优先稳定键（sourceId + 年份 + 规范化剧名 + 集号），其次当前身份，
///       最后标题兼容旧缓存；同名冲突才追加 " (N)"。
/// @note 1000 个候选仍冲突时退回“名称__8位身份摘要”保证可落盘。
QString resolvedCachePath(const MediaItem &item)
{
    const QString root = QDir::cleanPath(MediaCache::rootDir());
    const QString base = safeEntryName(item.displayName(), item.type);
    const QString identity = MediaCache::cacheIdentity(item);
    const QString cacheKey = MediaCache::videoCacheKey(item);
    // 旧缓存没有 cacheKey；用 identity 还原标题作为一次性兼容依据。
    const QString itemTitleKey = compactCacheToken(item.title);

    // 绝大多数条目就落在候选 0：先读一次旁车确认归属，命中就不再为“改名兼容”
    // 列举整层缓存目录。那次扫描要给每个目录读一遍 JSON，而播放结束释放句柄、
    // 删除条目都会按条目调用，几十条叠加足以把界面拖住几秒。
    const QString primaryBody = root + QLatin1Char('/') + base
                                + (item.type == MediaType::Video
                                       ? QStringLiteral("/media")
                                       : QString());
    if (completeStateMatches(primaryBody, identity, cacheKey))
        return primaryBody;

    // 稳定键命中已有目录时直接复用，不再依赖当前标题生成的候选名。
    const QString stablePath = pathByStableKey(root, cacheKey);
    if (!stablePath.isEmpty())
        return stablePath;

    for (int index = 0; index < 1000; ++index) {
        const QString name = candidateName(base, index);
        QString path;
        bool reusable = false;
        if (item.type == MediaType::Video) {
            const QString folder = root + QLatin1Char('/') + name;
            // 影视条目是一个目录，正文固定叫 media，不带后缀。
            path = folder + QStringLiteral("/media");
            const QFileInfo folderInfo(folder);
            if (folderInfo.exists() && !folderInfo.isDir())
                continue;
            if (!folderInfo.exists())
                reusable = true;
        } else {
            // 音乐条目直接放缓存根目录，一个条目一个文件，不带后缀。
            path = root + QLatin1Char('/') + name;
            const QFileInfo dataInfo(path);
            if (dataInfo.exists() && dataInfo.isDir())
                continue;
            if (!dataInfo.exists())
                reusable = true;
        }

        MediaCache::State state;
        const QFileInfo metaInfo(MediaCache::metaPathForFile(path));
        if (metaInfo.exists()) {
            if (!MediaCache::readState(path, &state))
                continue;
            if (state.identity == identity)
                return path;
            if (!cacheKey.isEmpty() && state.cacheKey == cacheKey)
                return path;
            // 升级前完成的缓存没有 cacheKey；标题完全一致时视为同一集。
            // 影视标题已包含剧名和集号，不能为一次线路切换就另建 "(2)"。
            if (!cacheKey.isEmpty() && state.cacheKey.isEmpty()
                && compactCacheToken(identityTitle(state.identity)) == itemTitleKey) {
                return path;
            }
            continue;
        }

        // 未完成缓存没有旁车 JSON，但有身份标记。命中同一条目时继续用原目录，
        // 否则退出后重启会被当成“占用冲突”改选 " (2)"，已下好的分片白费。
        if (item.type == MediaType::Video && !reusable) {
            const QString partialIdentity = MediaCache::readPartialIdentity(path);
            if (partialIdentity == identity)
                return path;
            if (!cacheKey.isEmpty() && MediaCache::readPartialCacheKey(path) == cacheKey)
                return path;
            if (!cacheKey.isEmpty() && !partialIdentity.isEmpty()
                && compactCacheToken(identityTitle(partialIdentity)) == itemTitleKey) {
                return path;
            }
            // 没有标记但目录为空，才是可复用的干净目录；非空残留不能覆盖。
            if (!QDir(QFileInfo(path).absolutePath()).isEmpty())
                continue;
            reusable = true;
        }
        if (reusable)
            return path;
    }
    // 极端同名情况下仍保证能落盘：短哈希是稳定且唯一的最后手段。
    MVP_LOG_WARNING(lcMediaCache) << "同名缓存候选已用尽，使用短哈希兜底" << base;
    return root + QLatin1Char('/') + base + QStringLiteral("__") + identityDigest(item, 8)
           + (item.type == MediaType::Video ? QStringLiteral("/media") : QString());
}

/// 删除时必须找到“当前实际占用”的条目路径，而不能复用 `resolvedCachePath`
/// 的“可写候选”逻辑。`removeForItem` 会先删正文再删 JSON；如果正文因文件
/// 句柄未释放而删除失败，再次进入时 JSON 仍在，身份还能定位到同一文件。
/// 反过来，一旦先删 JSON，正文就变成没有身份的孤儿，候选会跳到 `(2)`，
/// 重试永远删不到真正被占用的文件。这里把无 JSON 的残留正文也视为待删目标。
/// @brief 为删除操作定位“当前实际占用”的缓存正文路径。
/// @param item 媒体条目。
/// @return 命中的正文路径；没有残留时返回候选 0（调用方按“无需删除”处理）。
/// @note 与 resolvedCachePath() 的“可写候选”语义不同：这里把无 JSON 的残留正文
///       也视为待删目标，并且先删正文后删 JSON，保证删除失败重试时仍能定位。
QString removalPathForItem(const MediaItem &item)
{
    const QString root = QDir::cleanPath(MediaCache::rootDir());
    const QString base = safeEntryName(item.displayName(), item.type);
    const QString identity = MediaCache::cacheIdentity(item);
    const QString cacheKey = MediaCache::videoCacheKey(item);

    // 只列举一次缓存根，用名字集合判断候选位是否存在，绝不逐位 stat：
    // 删除入口几乎每次都从候选 0 找起，而“没有缓存”的条目以前要跑满
    // 1000 个候选位 × 2 次存在性探测，一条就是两千次系统调用。
    const QSet<QString> existingNames = rootEntryNames(root);

    for (int index = 0; index < 1000; ++index) {
        const QString name = candidateName(base, index);
        if (!existingNames.contains(name))
            continue; // 目录/文件根本不存在，无需再探测正文与旁车
        QString path;
        if (item.type == MediaType::Video) {
            path = root + QLatin1Char('/') + name + QStringLiteral("/media");
        } else {
            path = root + QLatin1Char('/') + name;
        }
        if (!QFileInfo::exists(path)
            && !QFileInfo::exists(MediaCache::partialStatePathForFile(path)))
            continue;

        const QFileInfo metaInfo(MediaCache::metaPathForFile(path));
        if (!metaInfo.exists()) {
            // 未完成缓存有身份标记时必须核对归属：同名条目的半成品不能被
            // 另一条目的删除操作误删，否则用户会丢掉正在下载的进度。
            const bool hasPartialMarker =
                QFileInfo::exists(MediaCache::partialStatePathForFile(path));
            const QString partialIdentity = MediaCache::readPartialIdentity(path);
            const bool sameStableKey = !cacheKey.isEmpty()
                && MediaCache::readPartialCacheKey(path) == cacheKey;
            if (!hasPartialMarker || partialIdentity == identity || sameStableKey)
                return path;
            continue;
        }

        MediaCache::State state;
        if (MediaCache::readState(path, &state)
            && (state.identity == identity
                || (!cacheKey.isEmpty() && state.cacheKey == cacheKey))) {
            return path;
        }
    }

    // 1000 个常规候选位全被占用时，resolvedCachePath 会退到短哈希兜底路径；
    // 删除也必须覆盖这条路径，否则条目删除后正文和旁车会永久成为孤儿。
    const QString fallback = root + QLatin1Char('/') + base + QStringLiteral("__")
                             + identityDigest(item, 8)
                             + (item.type == MediaType::Video ? QStringLiteral("/media")
                                                              : QString());
    if (QFileInfo::exists(fallback)
        || QFileInfo::exists(MediaCache::partialStatePathForFile(fallback))) {
        const QFileInfo metaInfo(MediaCache::metaPathForFile(fallback));
        if (!metaInfo.exists()) {
            const bool hasPartialMarker =
                QFileInfo::exists(MediaCache::partialStatePathForFile(fallback));
            const QString partialIdentity = MediaCache::readPartialIdentity(fallback);
            const bool sameStableKey = !cacheKey.isEmpty()
                && MediaCache::readPartialCacheKey(fallback) == cacheKey;
            if (!hasPartialMarker || partialIdentity == identity || sameStableKey)
                return fallback;
        } else {
            MediaCache::State state;
            if (MediaCache::readState(fallback, &state)
                && (state.identity == identity
                    || (!cacheKey.isEmpty() && state.cacheKey == cacheKey)))
                return fallback;
        }
    }

    // 没有任何匹配残留：返回一个缓存根内的哨兵路径，让 removeForItem 的空删除
    // 路径保持成功，同时绝不能把“候选 0 属于同名别的条目”误当成待删正文。
    return root + QLatin1Char('/') + QStringLiteral(".__mvp-nocache__")
           + identityDigest(item, 8)
           + (item.type == MediaType::Video ? QStringLiteral("/media") : QString());
}

// Windows 路径大小写不敏感；状态文件里的旧路径可能用了不同盘符/目录大小写。
// 判断归属时必须跟文件系统语义一致，否则有效缓存会被当成根外路径丢掉标记。
constexpr Qt::CaseSensitivity kCachePathCase =
#if defined(Q_OS_WIN)
    Qt::CaseInsensitive;
#else
    Qt::CaseSensitive;
#endif

bool sameCachePath(const QString &left, const QString &right)
{
    return left.compare(right, kCachePathCase) == 0;
}

bool isBelowCacheRoot(const QString &path, const QString &cacheRoot)
{
    if (path.size() <= cacheRoot.size())
        return false;
    return path.at(cacheRoot.size()) == QLatin1Char('/')
           && path.left(cacheRoot.size()).compare(cacheRoot, kCachePathCase) == 0;
}

} // namespace

namespace MediaCache {

/// @brief 缓存根目录（Data/media-cache）。
QString rootDir()
{
    return StoragePaths::dataFile(QStringLiteral("media-cache"));
}

/// @brief 计算缓存归属身份。
/// @param item 媒体条目。
/// @return 本地条目直接用 mediaIdentity；网页条目用 webUrl+标题；在线条目用
///         去查询串的播放地址、类型、标题、作者、源 id 与稳定 id 参数拼成。
/// @note 签名、过期时间等易变参数不参与身份，否则同一首歌每次重播都会新建缓存；
///       `uid`/`paid` 等账号或状态参数也不能盖过真正的媒体 id，否则会串用缓存。
QString cacheIdentity(const MediaItem &item)
{
    if (!item.online)
        return mediaIdentity(item);
    // 网页条目沿用 mediaIdentity 的 webUrl+标题规则，避免两处身份算法漂移。
    if (!item.webUrl.isEmpty() && item.webUrl.isValid())
        return mediaIdentity(item);

    QUrl bare = preferredPlaybackUrl(item);
    bare.setQuery(QString());
    bare.setFragment(QString());
    const QString stableId = stableMediaId(item.url);
    return QStringLiteral("url:") + bare.toString() + QLatin1Char('#')
           + QString::number(static_cast<int>(item.type)) + QLatin1Char('#') + item.title
           + QLatin1Char('#') + item.artist + QLatin1Char('#') + item.sourceId
           + QLatin1Char('#') + stableId;
}

/// @brief 影视条目的稳定缓存键。
/// @note identity 继续保留原 webUrl 语义，播放列表去重不能跟着改；只有缓存
///       目录归属改用这个键。同一集换线路、换播放页地址时，键保持不变。
QString videoCacheKey(const MediaItem &item)
{
    if (item.type != MediaType::Video)
        return QString();
    // 没有来源标识时无法区分“同一集换线路”和“同名不同内容”，
    // 稳定键会误合并甚至误删，必须退回原有的 webUrl+标题身份。
    if (item.sourceId.trimmed().isEmpty())
        return QString();
    const auto seriesEpisode = splitVideoSeriesEpisode(item);
    const QString series = seriesEpisode.first;
    const QString episode = seriesEpisode.second.isEmpty()
                                ? compactCacheToken(item.title)
                                : seriesEpisode.second;
    // sourceId 参与稳定键；同一来源换线路/换签名不会改键，不同来源不会误合并。
    const QString source = compactCacheToken(item.sourceId);
    return QStringLiteral("video:") + source + QLatin1Char('#')
           + compactCacheToken(item.year) + QLatin1Char('#') + series
           + QLatin1Char('#') + episode;
}

/// @brief 条目的缓存文件名基名（已清洗成单级安全名）。
QString entryBaseName(const MediaItem &item)
{
    return safeEntryName(item.displayName(), item.type);
}

/// @brief 条目缓存所在目录：音乐为缓存根目录，影视为条目目录。
QString directoryForItem(const MediaItem &item) {
    if (item.type == MediaType::Music)
        return rootDir();
    return QFileInfo(filePathForItem(item)).absolutePath();
}

/// @brief 条目缓存正文的目标路径。
QString filePathForItem(const MediaItem &item)
{
    return resolvedCachePath(item);
}

/// @brief 正文对应的旁车元数据路径（正文路径加 ".json"）。
QString metaPathForFile(const QString &cachePath)
{
    // 正文故意不带后缀，真实格式写在紧邻的 `<正文>.json` 里。
    return cachePath + QStringLiteral(".json");
}

/// @brief 未完成缓存的身份标记路径；与完成后的旁车 JSON 分开。
QString partialStatePathForFile(const QString &cachePath)
{
    return cachePath + QStringLiteral(".partial.json");
}

/// @brief 写入未完成缓存身份，供下次启动找回同一个条目目录。
bool writePartialIdentity(const QString &cachePath, const QString &identity,
                          const QString &cacheKey)
{
    if (cachePath.isEmpty() || identity.isEmpty())
        return false;

    QJsonObject object;
    object.insert(QStringLiteral("version"), 1);
    object.insert(QStringLiteral("identity"), identity);
    if (!cacheKey.isEmpty())
        object.insert(QStringLiteral("cacheKey"), cacheKey);
    object.insert(QStringLiteral("updatedAt"),
                  static_cast<double>(QDateTime::currentMSecsSinceEpoch()));

    QSaveFile file(partialStatePathForFile(cachePath));
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcMediaCache) << "未完成缓存身份文件无法写入" << cachePath;
        return false;
    }
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        MVP_LOG_WARNING(lcMediaCache) << "未完成缓存身份文件写入不完整" << cachePath;
        return false;
    }
    return file.commit();
}

/// @brief 读取未完成缓存身份；标记缺失/损坏时返回空。
QString readPartialIdentity(const QString &cachePath)
{
    QFile file(partialStatePathForFile(cachePath));
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return QString();
    const QJsonObject object = document.object();
    if (object.value(QStringLiteral("version")).toInt(-1) != 1)
        return QString();
    return object.value(QStringLiteral("identity")).toString();
}

/// @brief 读取未完成缓存里的稳定键；旧标记没有该字段时返回空。
QString readPartialCacheKey(const QString &cachePath)
{
    QFile file(partialStatePathForFile(cachePath));
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    if (object.value(QStringLiteral("version")).toInt(-1) != 1)
        return QString();
    return object.value(QStringLiteral("cacheKey")).toString();
}

/// @brief 删除未完成缓存身份标记；完成/失败/用户删除后调用。
bool removePartialIdentity(const QString &cachePath)
{
    if (cachePath.isEmpty())
        return true;
    const bool removed = !QFileInfo::exists(partialStatePathForFile(cachePath))
           || QFile::remove(partialStatePathForFile(cachePath));
    if (!removed)
        MVP_LOG_WARNING(lcMediaCache) << "未完成缓存身份文件删除失败" << cachePath;
    return removed;
}

/// @brief 缓存中心的置顶标记路径；与正文、旁车 JSON 分开。
QString pinPathForFile(const QString &cachePath)
{
    return cachePath + QStringLiteral(".pin");
}

/// @brief 读取置顶标记；标记存在即视为保留，不解析内容。
bool isPinned(const QString &cachePath)
{
    return !cachePath.isEmpty() && QFileInfo::exists(pinPathForFile(cachePath));
}

/// @brief 写入/删除置顶标记。
/// @note 只允许 media-cache 根内路径；标记写入失败返回 false，调用方必须提示。
bool setPinned(const QString &cachePath, bool pinned)
{
    if (!isManagedCachePath(cachePath))
        return false;
    if (!pinned)
        return !QFileInfo::exists(pinPathForFile(cachePath))
               || QFile::remove(pinPathForFile(cachePath));
    QSaveFile file(pinPathForFile(cachePath));
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray payload("pinned\n");
    if (file.write(payload) != payload.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

/// @brief 递归统计一个条目目录的磁盘占用（影视条目可能还有分片/续传状态）。
/// @note 入口对界面线程开放，但影视条目分片多时是重 I/O；界面应交给
///       CacheIoService 在后台线程调用，扫描接口本身不阻塞调用方以外的逻辑。
qint64 directoryBytes(const QString &path)
{
    qint64 total = 0;
    QDirIterator it(path, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

/// @brief 统计缓存根整棵树：体积、文件数与各类标记数量。
/// @note 只读；不创建目录、不修正旁车。诊断包导出与缓存汇总共用同一口径，
///       避免两个入口对“占用/文件数”给出不同数字。
TreeStats scanTree(const QString &root)
{
    TreeStats stats;
    QDir directory(root);
    if (!directory.exists())
        return stats;
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        stats.totalBytes += info.size();
        ++stats.files;
        const QString name = info.fileName();
        if (name.endsWith(QStringLiteral(".partial.json")))
            ++stats.partialMarkers;
        else if (name.endsWith(QStringLiteral(".resume.json")))
            ++stats.resumeMarkers;
        else if (name.endsWith(QStringLiteral(".json")))
            ++stats.completeMarkers;
    }
    return stats;
}

namespace {

/// @brief 从缓存身份还原标题/作者/类型，避免缓存中心只显示清洗后的文件名。
/// @note 只解析本应用写入的 `url:` / `web:` / `file:` 三种格式；格式不认识时
///       保留目录名，不猜测内容。
void applyIdentity(Entry *entry, const QString &identity)
{
    entry->identity = identity;
    if (identity.startsWith(QLatin1String("url:"))) {
        const QStringList parts = identity.split(QLatin1Char('#'));
        if (parts.size() >= 6) {
            const int type = parts.at(1).toInt();
            if (type == static_cast<int>(MediaType::Video))
                entry->type = MediaType::Video;
            else if (type == static_cast<int>(MediaType::Music))
                entry->type = MediaType::Music;
            entry->title = parts.at(2);
            entry->artist = parts.at(3);
            entry->sourceId = parts.at(4);
        }
    } else if (identity.startsWith(QLatin1String("web:"))) {
        const QString body = identity.mid(4);
        const int separator = body.lastIndexOf(QLatin1Char('#'));
        if (separator > 0)
            entry->title = body.mid(separator + 1);
    }

    if (!entry->title.isEmpty()) {
        entry->displayName = entry->artist.isEmpty()
                                 ? entry->title
                                 : QStringLiteral("%1 - %2").arg(entry->title, entry->artist);
    }
}

} // namespace

/// @brief 扫描缓存根并生成缓存中心快照。
/// @note 只读：绝不调用 adoptLegacyCache()、不创建目录、不修正旁车。
///       影视条目按目录聚合磁盘占用；音乐条目按单文件统计。
///       includeDirectorySizes 为 false 时不递归统计影视目录，Entry::bytes 置 0，
///       交给调用方的后台任务补算，避免界面线程在分片树里逐个 stat。
QVector<Entry> listEntries(bool includeDirectorySizes)
{
    QVector<Entry> entries;
    const QString root = QDir::cleanPath(rootDir());
    QDir rootDir(root);
    if (!rootDir.exists())
        return entries;

    auto makeEntry = [includeDirectorySizes](const QString &bodyPath, MediaType type,
                                             const QString &fallbackName) {
        Entry entry;
        entry.bodyPath = QDir::cleanPath(bodyPath);
        entry.type = type;
        entry.title = fallbackName;
        entry.displayName = fallbackName;

        const QString metaPath = metaPathForFile(entry.bodyPath);
        const QString partialPath = partialStatePathForFile(entry.bodyPath);
        const bool hasMeta = QFileInfo::exists(metaPath);
        const bool hasPartial = QFileInfo::exists(partialPath);
        State state;
        const bool hasState = readState(entry.bodyPath, &state);
        if (hasState) {
            entry.url = state.url;
            entry.cacheKey = state.cacheKey;
            entry.extension = state.extension;
            entry.totalBytes = state.totalBytes;
            entry.updatedAtMs = state.updatedAtMs;
            applyIdentity(&entry, state.identity);
        } else {
            const QString partialIdentity = readPartialIdentity(entry.bodyPath);
            if (!partialIdentity.isEmpty())
                applyIdentity(&entry, partialIdentity);
            entry.cacheKey = readPartialCacheKey(entry.bodyPath);
            entry.metadataMissing = hasMeta || hasPartial;
        }

        if (entry.type == MediaType::Video) {
            // 目录统计是可选的：界面线程默认不算，后台补算后回填。
            entry.bytes = includeDirectorySizes
                              ? directoryBytes(QFileInfo(entry.bodyPath).absolutePath())
                              : 0;
            // 条目目录本身不存在时，目录统计为 0；仍保留旁车/标记让用户清理。
            const QString dir = QFileInfo(entry.bodyPath).absolutePath();
            if (QFileInfo::exists(dir)) {
                const QFileInfo dirInfo(dir);
                entry.updatedAtMs = qMax(entry.updatedAtMs,
                                         dirInfo.lastModified().toMSecsSinceEpoch());
            }
        } else {
            entry.bytes = fileSize(entry.bodyPath);
        }
        entry.bodyBytes = fileSize(entry.bodyPath);
        const QFileInfo bodyInfo(entry.bodyPath);
        if (bodyInfo.exists()) {
            entry.updatedAtMs = qMax(entry.updatedAtMs,
                                     bodyInfo.lastModified().toMSecsSinceEpoch());
            // “最后使用”优先取最近读取时间；Windows 关闭 last access 更新时
            // 该值与写入时间相同，仍能退回缓存最后写入时间。
            const QDateTime lastRead = bodyInfo.lastRead();
            if (lastRead.isValid()) {
                entry.updatedAtMs = qMax(entry.updatedAtMs,
                                         lastRead.toMSecsSinceEpoch());
            }
        }
        if (entry.updatedAtMs <= 0 && QFileInfo::exists(metaPath)) {
            entry.updatedAtMs = QFileInfo(metaPath).lastModified().toMSecsSinceEpoch();
        }
        if (entry.updatedAtMs <= 0 && QFileInfo::exists(partialPath)) {
            entry.updatedAtMs = QFileInfo(partialPath).lastModified().toMSecsSinceEpoch();
        }
        if (entry.updatedAtMs <= 0) {
            entry.updatedAtMs = QDateTime::currentMSecsSinceEpoch();
        }

        entry.hls = entry.extension.compare(QLatin1String(".mp4"), Qt::CaseInsensitive) == 0
                    && (entry.url.path().endsWith(QLatin1String(".m3u8"),
                                                 Qt::CaseInsensitive)
                        || QFileInfo::exists(entry.bodyPath
                                             + QStringLiteral(".video.resume.json")));
        if (entry.totalBytes > 0 && entry.bodyBytes == entry.totalBytes)
            entry.complete = true;
        else if (hasState && state.complete && entry.bodyBytes > 0)
            entry.complete = true; // 元数据已标记完成但大小字段缺失时按完成处理
        if (hasState && entry.totalBytes > 0 && entry.bodyBytes != entry.totalBytes)
            entry.damaged = true;
        if (!entry.complete)
            entry.partial = hasPartial || !hasMeta || entry.bodyBytes > 0;
        entry.active = isActivePlaybackPath(entry.bodyPath);
        entry.pinned = isPinned(entry.bodyPath);
        return entry;
    };

    // 音乐：缓存根下的普通文件；跳过所有旁车 JSON 和置顶标记。
    const QFileInfoList files = rootDir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot,
                                                      QDir::Name);
    for (const QFileInfo &info : files) {
        const QString name = info.fileName();
        if (name.endsWith(QLatin1String(".json"), Qt::CaseInsensitive)
            || name.endsWith(QLatin1String(".pin"), Qt::CaseInsensitive)
            || name.endsWith(QLatin1String(".mvpdownload"), Qt::CaseInsensitive)) {
            continue;
        }
        entries.append(makeEntry(info.absoluteFilePath(), MediaType::Music, name));
    }

    // 影视：缓存根下一层条目目录，正文固定为 media；目录内还有分片/续传状态。
    const QFileInfoList dirs = rootDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot,
                                                     QDir::Name);
    for (const QFileInfo &info : dirs) {
        const QString body = info.absoluteFilePath() + QStringLiteral("/media");
        const QString meta = metaPathForFile(body);
        const QString partial = partialStatePathForFile(body);
        const QString resume = body + QStringLiteral(".video.resume.json");
        const bool hasAny = QFileInfo::exists(body) || QFileInfo::exists(meta)
                            || QFileInfo::exists(partial) || QFileInfo::exists(resume)
                            || QFileInfo::exists(pinPathForFile(body));
        if (!hasAny)
            continue;
        entries.append(makeEntry(body, MediaType::Video, info.fileName()));
    }

    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.pinned != b.pinned)
            return a.pinned;
        return a.updatedAtMs > b.updatedAtMs;
    });
    return entries;
}

/// @brief 缓存根目录下存在但不是可识别缓存的目录数量。
/// @note 只统计影视条目目录的同一层；音乐正文是根目录文件，不参与。
int ignoredDirectoryCount()
{
    const QString root = QDir::cleanPath(rootDir());
    QDir rootDir(root);
    if (!rootDir.exists())
        return 0;
    int ignored = 0;
    const QFileInfoList dirs = rootDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot,
                                                     QDir::Name);
    for (const QFileInfo &info : dirs) {
        const QString body = info.absoluteFilePath() + QStringLiteral("/media");
        const QString meta = metaPathForFile(body);
        const QString partial = partialStatePathForFile(body);
        const QString resume = body + QStringLiteral(".video.resume.json");
        if (!QFileInfo::exists(body) && !QFileInfo::exists(meta)
            && !QFileInfo::exists(partial) && !QFileInfo::exists(resume)
            && !QFileInfo::exists(pinPathForFile(body))) {
            ++ignored;
        }
    }
    return ignored;
}

/// @brief 计算重复影视缓存副本的待删路径。
/// @return 每个“同剧同集”分组只保留一份；返回其余副本的正文路径。
/// @note 只规划不删除。命中正在播放的分组整体跳过，避免把播放现场删坏。
QVector<QString> duplicateCachePathsToRemove()
{
    QVector<QString> removePaths;
    const QVector<Entry> entries = listEntries();

    // 旧缓存没有 cacheKey，只能按去掉 " (2)" 的显示名 + 来源分组；
    // 这两个字段都来自旁车 identity，不会把目录后缀当成剧名。
    static const QRegularExpression suffixPattern(QStringLiteral("\\s*\\(\\d+\\)\\s*$"));
    QHash<QString, QVector<int>> groups;
    for (int i = 0; i < entries.size(); ++i) {
        const Entry &entry = entries.at(i);
        if (entry.type != MediaType::Video)
            continue;
        QString groupKey;
        if (!entry.cacheKey.isEmpty()) {
            groupKey = QStringLiteral("key:") + entry.cacheKey;
        } else {
            QString name = entry.displayName;
            name.remove(suffixPattern);
            groupKey = QStringLiteral("name:") + compactCacheToken(name)
                       + QLatin1Char('#') + compactCacheToken(entry.sourceId);
        }
        groups[groupKey].append(i);
    }

    for (auto it = groups.cbegin(); it != groups.cend(); ++it) {
        const QVector<int> &rows = it.value();
        if (rows.size() < 2)
            continue;
        bool active = false;
        for (int row : rows)
            active = active || entries.at(row).active;
        if (active)
            continue;

        int keep = rows.first();
        for (int row : rows) {
            const Entry &candidate = entries.at(row);
            const Entry &current = entries.at(keep);
            // 用户标记“保留”的副本优先留下：合并重复属于自动清理，
            // 不能把用户明确保留的那份当多余副本删掉。
            if (candidate.pinned != current.pinned) {
                if (candidate.pinned)
                    keep = row;
                continue;
            }
            if (candidate.complete != current.complete) {
                if (candidate.complete)
                    keep = row;
                continue;
            }
            if (candidate.bytes != current.bytes) {
                if (candidate.bytes > current.bytes)
                    keep = row;
                continue;
            }
            if (candidate.updatedAtMs > current.updatedAtMs)
                keep = row;
        }
        for (int row : rows) {
            // 其余被标记保留的副本也不参与自动合并，留给用户自己在缓存中心处理。
            if (row == keep || entries.at(row).pinned)
                continue;
            removePaths.append(entries.at(row).bodyPath);
        }
    }
    return removePaths;
}

/// @brief 标记当前播放器正在读取的缓存正文；传空路径清除。
void setActivePlaybackPath(const QString &cachePath)
{
    const QString cleaned = cachePath.trimmed().isEmpty()
                                ? QString()
                                : QDir::cleanPath(QFileInfo(cachePath).absoluteFilePath());
    QMutexLocker locker(&g_activePlaybackMutex);
    g_activePlaybackPath = cleaned;
}

/// @brief 标记后台 HLS 构建器正在写入的缓存正文；传空路径清除。
void setActiveCacheBuildPath(const QString &cachePath)
{
    const QString cleaned = cachePath.trimmed().isEmpty()
                                ? QString()
                                : QDir::cleanPath(QFileInfo(cachePath).absoluteFilePath());
    QMutexLocker locker(&g_activePlaybackMutex);
    g_activeCacheBuildPath = cleaned;
}

namespace {

/// 候选路径是否覆盖了某个活动登记路径（同一正文、包含正文，或影视同目录）。
bool activePathCovers(const QString &candidate, const QString &active)
{
    if (candidate.isEmpty() || active.isEmpty())
        return false;
    if (sameCachePath(candidate, active))
        return true;
    // 候选是影视条目目录、正文在目录内：删除整个目录同样会带走正在读的文件。
    if (isBelowCacheRoot(active, candidate))
        return true;
    // 正文无后缀但轨道旁车是 media.ts/.mp4；同一条目目录内要一起保护。
    // 音乐正文直接位于缓存根，父目录相同不代表同一条目，不能用这个条件。
    const QString root = QDir::cleanPath(rootDir());
    const QString candidateDir = QFileInfo(candidate).absolutePath();
    if (!sameCachePath(candidateDir, root)) {
        const QString activeDir = QFileInfo(active).absolutePath();
        if (sameCachePath(activeDir, candidateDir))
            return true;
    }
    return false;
}

} // namespace

/// @brief 判断候选路径是否正被当前播放器读取，或正被后台 HLS 构建器写入。
/// @return 命中任一活动登记返回 true。
/// @note 音乐条目都直接位于缓存根，不能按父目录判断，否则会保护整片音乐缓存；
///       只有影视条目各自的子目录才允许按父目录整体保护。
bool isActivePlaybackPath(const QString &cachePath)
{
    if (cachePath.trimmed().isEmpty())
        return false;
    const QString candidate = QDir::cleanPath(QFileInfo(cachePath).absoluteFilePath());

    QMutexLocker locker(&g_activePlaybackMutex);
    return activePathCovers(candidate, g_activePlaybackPath)
           || activePathCovers(candidate, g_activeCacheBuildPath);
}

/// @brief 删除单个条目的缓存，并清理旧版 `<hash>/` 布局。
/// @param item 媒体条目。
/// @param force 用户明确要求删除时为 true，忽略置顶标记。
/// @return 全部删除成功（或被置顶保留）返回 true；正文被占用或路径越界返回 false。
/// @note 只允许操作 media-cache 下的路径；先删正文、后删 JSON，正文没删掉时保留 JSON
///       以便下次重试仍能定位同一文件。
bool removeForItem(const MediaItem &item, bool force)
{
    const QString cacheRoot = QDir::cleanPath(rootDir());
    const QString path = QDir::cleanPath(removalPathForItem(item));
    const QString meta = QDir::cleanPath(metaPathForFile(path));
    bool ok = true;
    if (!force && isPinned(path)) {
        // 自动清理（下载完成、删列表条目、合并重复）必须尊重“保留”。
        // 返回 true 表示这条不需要再重试，避免后台任务每 10 秒空转一次。
        MVP_LOG_INFO(lcMediaCache) << "条目已标记保留，跳过自动清理" << path;
        return true;
    }
    if (isActivePlaybackPath(path)) {
        MVP_LOG_INFO(lcMediaCache) << "缓存正在播放或写入，延后删除" << path;
        return false;
    }
    MVP_LOG_INFO(lcMediaCache) << "开始删除条目缓存"
                               << (item.type == MediaType::Video ? QStringLiteral("影视")
                                                                 : QStringLiteral("音乐"))
                               << item.displayName() << path;

    if (item.type == MediaType::Video) {
        const QString dir = QFileInfo(path).absolutePath();
        // 只允许删 media-cache 下这一层条目目录，防止路径计算异常时误删别处。
        if (dir.isEmpty() || dir == cacheRoot
            || !dir.startsWith(cacheRoot + QLatin1Char('/'))) {
            MVP_LOG_WARNING(lcMediaCache) << "影视缓存目录越界，拒绝删除" << path;
            return false;
        }
        // 先删正文；正文被播放器短暂占用时保留其余文件，下一次重试还能
        // 靠身份标记找到同一个目录。正文删掉后整个条目目录都可回收。
        if (QFileInfo::exists(path))
            ok = QFile::remove(path) && ok;
        if (QFileInfo::exists(path)) {
            MVP_LOG_WARNING(lcMediaCache) << "影视缓存正文仍被占用，保留目录稍后重试" << path;
            return false;
        }
        if (QFileInfo::exists(meta))
            ok = QFile::remove(meta) && ok;
        removePartialIdentity(path);
        if (QFileInfo::exists(pinPathForFile(path)))
            ok = QFile::remove(pinPathForFile(path)) && ok;
        if (QDir(dir).exists())
            ok = QDir(dir).removeRecursively() && ok;
    } else {
        if (path.isEmpty() || path == cacheRoot
            || !path.startsWith(cacheRoot + QLatin1Char('/'))) {
            MVP_LOG_WARNING(lcMediaCache) << "音乐缓存路径越界，拒绝删除" << path;
            return false;
        }
        if (QFileInfo::exists(path))
            ok = QFile::remove(path) && ok;
        // 正文没删掉就保留旁车 JSON；重试时才能继续定位这个正文。
        if (QFileInfo::exists(path)) {
            MVP_LOG_WARNING(lcMediaCache) << "音乐缓存正文仍被占用，保留旁车稍后重试" << path;
            return false;
        }
        if (QFileInfo::exists(meta))
            ok = QFile::remove(meta) && ok;
    }

    // 置顶标记不是正文；正文删除成功后才清掉，删除失败时保留标记供下次重试。
    if (!QFileInfo::exists(path) && QFileInfo::exists(pinPathForFile(path)))
        ok = QFile::remove(pinPathForFile(path)) && ok;

    // 第一轮缓存是 `<32 位哈希>/media.<ext>`；删除条目时连旧布局一起清掉，
    // 避免用户升级后删了列表却留下看不见的孤儿目录。查询串稳定参数改造
    // 前后哈希口径不同，两种都要清。
    for (const QString &digest : {identityDigest(item, 32), legacyIdentityDigest(item, 32)}) {
        const QString legacy = cacheRoot + QLatin1Char('/') + digest;
        if (QDir(legacy).exists())
            ok = QDir(legacy).removeRecursively() && ok;
    }
    if (ok)
        MVP_LOG_INFO(lcMediaCache) << "条目缓存删除完成" << path;
    else
        MVP_LOG_WARNING(lcMediaCache) << "条目缓存删除不完整，将在后续重试" << path;
    return ok;
}

/// @brief 判断路径是否是 media-cache 能管理的正文路径。
/// @note 缓存根本身不能当正文删；根外路径即使存在也不归本应用管，
///       调用方必须把它当成失效标记，而不是反复重试。
bool isManagedCachePath(const QString &cachePath)
{
    if (cachePath.isEmpty())
        return false;
    const QString cacheRoot = QDir::cleanPath(rootDir());
    const QString path = QDir::cleanPath(cachePath);
    return !sameCachePath(path, cacheRoot) && isBelowCacheRoot(path, cacheRoot);
}

/// @brief 按已知缓存路径删除正文、旁车 JSON 和空条目目录。
/// @param cachePath 正文路径。
/// @param force 用户明确要求删除时为 true，忽略置顶标记。
/// @return 删除成功（或被置顶保留）返回 true；路径在缓存根之外或正文仍被占用返回 false。
bool removeCachePath(const QString &cachePath, bool force)
{
    if (!isManagedCachePath(cachePath))
        return false;

    const QString cacheRoot = QDir::cleanPath(rootDir());
    const QString path = QDir::cleanPath(cachePath);

    const QString meta = QDir::cleanPath(metaPathForFile(path));
    bool ok = true;
    if (!force && isPinned(path)) {
        MVP_LOG_INFO(lcMediaCache) << "缓存已标记保留，跳过自动清理" << path;
        return true;
    }
    if (isActivePlaybackPath(path)) {
        MVP_LOG_INFO(lcMediaCache) << "缓存正在播放或写入，延后删除" << path;
        return false;
    }

    if (QFileInfo::exists(path))
        ok = QFile::remove(path) && ok;
    // 正文仍被播放器占用时不能先删元数据；否则下一次重试只剩一个
    // 找不到归属的正文，用户也无法从界面判断它属于哪一条。
    if (QFileInfo::exists(path))
        return false;
    if (QFileInfo::exists(meta))
        ok = QFile::remove(meta) && ok;
    removePartialIdentity(path);
    if (QFileInfo::exists(pinPathForFile(path)))
        ok = QFile::remove(pinPathForFile(path)) && ok;

    // 影视正文在 media-cache/<条目名>/media，正文删掉后整个条目目录都是
    // 本应用缓存（可能还有退出时保留的分片/续传状态），一并回收。
    // 音乐正文直接在根目录，父目录等于 root，不处理。
    const QString parent = QFileInfo(path).absolutePath();
    if (!sameCachePath(parent, cacheRoot) && isBelowCacheRoot(parent, cacheRoot)
        && QDir(parent).exists()) {
        ok = QDir(parent).removeRecursively() && ok;
    }

    return ok;
}

/// @brief 判断条目是否可做单文件播放缓存。
/// @return 只有在线且非 HLS 地址返回 true；HLS 交给流代理按分片缓存。
bool isCacheable(const MediaItem &item)
{
    if (!item.online)
        return false;
    const QUrl url = preferredPlaybackUrl(item);
    if (url.isEmpty() || !url.isValid())
        return false;
    // HLS 的主体是播放列表和分片，不存在单一可顺序读取的媒体文件；
    // 强行拼成一个文件会破坏分片索引与相对 URI，仍交给流代理按片缓存。
    return !isHlsUrl(url);
}

/// @brief 返回缓存正文大小；文件不存在或不是普通文件时返回 0。
qint64 fileSize(const QString &cachePath)
{
    QFileInfo info(cachePath);
    return info.exists() && info.isFile() ? info.size() : 0;
}

/// @brief 读取正文旁车元数据。
/// @param cachePath 正文路径。
/// @param state 输出状态，必须非空。
/// @return 文件可读、JSON 合法且版本匹配时返回 true。
bool readState(const QString &cachePath, State *state)
{
    if (state == nullptr || cachePath.isEmpty())
        return false;
    QFile file(metaPathForFile(cachePath));
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    if (object.value(QStringLiteral("version")).toInt() != kMetaVersion)
        return false;

    State loaded;
    loaded.identity = object.value(QStringLiteral("identity")).toString();
    loaded.cacheKey = object.value(QStringLiteral("cacheKey")).toString();
    loaded.url = QUrl(object.value(QStringLiteral("url")).toString());
    loaded.contentType = object.value(QStringLiteral("contentType")).toString();
    loaded.extension = object.value(QStringLiteral("extension")).toString();
    loaded.totalBytes =
        static_cast<qint64>(object.value(QStringLiteral("total")).toDouble(-1));
    loaded.complete = object.value(QStringLiteral("complete")).toBool();
    loaded.updatedAtMs =
        static_cast<qint64>(object.value(QStringLiteral("updatedAt")).toDouble());
    *state = loaded;
    return true;
}

/// @brief 原子写入旁车元数据。
/// @param cachePath 正文路径。
/// @param identity 缓存归属身份。
/// @param url 播放地址；写入时去掉查询串与片段。
/// @param contentType 响应类型。
/// @param totalBytes 完整大小，未知为 -1。
/// @param complete 是否已完整下载。
/// @param extension 正文扩展名；为空时按 URL/Content-Type 推断。
/// @return 提交成功返回 true；短写会 cancelWriting，避免提交截断 JSON。
bool writeState(const QString &cachePath, const QString &identity, const QUrl &url,
                const QByteArray &contentType, qint64 totalBytes, bool complete,
                const QString &extension, const QString &cacheKey)
{
    if (cachePath.isEmpty() || identity.isEmpty())
        return false;
    if (!QDir().mkpath(QFileInfo(cachePath).absolutePath())) {
        MVP_LOG_WARNING(lcMediaCache) << "缓存旁车目录创建失败" << cachePath;
        return false;
    }

    QJsonObject object;
    object.insert(QStringLiteral("version"), kMetaVersion);
    object.insert(QStringLiteral("identity"), identity);
    if (!cacheKey.isEmpty())
        object.insert(QStringLiteral("cacheKey"), cacheKey);
    // 地址只留 scheme/host/path：CDN 直链的查询串常带临时签名，
    // 缓存旁车没有理由把另一份短期凭据写到磁盘。
    QUrl safeUrl = url;
    safeUrl.setQuery(QString());
    safeUrl.setFragment(QString());
    object.insert(QStringLiteral("url"), safeUrl.toString());
    object.insert(QStringLiteral("contentType"), QString::fromLatin1(contentType));
    QString normalizedExtension = extension.trimmed().toLower();
    if (!normalizedExtension.isEmpty() && !normalizedExtension.startsWith(QLatin1Char('.')))
        normalizedExtension.prepend(QLatin1Char('.'));
    object.insert(QStringLiteral("extension"),
                  normalizedExtension.isEmpty()
                      ? safeExtensionFromUrl(url, contentType)
                      : normalizedExtension);
    object.insert(QStringLiteral("total"), static_cast<double>(totalBytes));
    object.insert(QStringLiteral("complete"), complete);
    object.insert(QStringLiteral("updatedAt"),
                  static_cast<double>(QDateTime::currentMSecsSinceEpoch()));

    QSaveFile file(metaPathForFile(cachePath));
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcMediaCache) << "缓存旁车文件无法写入" << cachePath;
        return false;
    }
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
    const qint64 written = file.write(payload);
    if (written != payload.size()) {
        // 磁盘满/配额不足时 QSaveFile 允许短写；不 cancel 就直接 commit
        // 会把截断的 JSON 当成新旁车提交，下一次 readState 失败后会丢掉
        // 已下好的缓存归属（正文还在，但程序再也找不到它）。
        file.cancelWriting();
        MVP_LOG_WARNING(lcMediaCache) << "缓存旁车写入不完整，已取消提交" << cachePath;
        return false;
    }
    if (!file.commit()) {
        MVP_LOG_WARNING(lcMediaCache) << "缓存旁车提交失败" << cachePath;
        return false;
    }
    MVP_LOG_DEBUG(lcMediaCache) << "缓存旁车写入完成" << cachePath;
    return true;
}

/// @brief 用网页解析前的原始地址复制一个只用于缓存身份查询的条目。
/// @note 原始 URL 有时是播放页/接口地址，`preferredPlaybackUrl()` 会被备用
///       MP4 抢走；清空备用地址并保留主地址，才能还原缓存写入时的身份。
MediaItem itemWithCacheAlias(const MediaItem &item, const QUrl &preResolutionUrl)
{
    MediaItem alias = item;
    alias.url = preResolutionUrl;
    alias.alternateUrls.clear();
    return alias;
}

/// @brief 返回解析前地址对应的缓存身份。
/// @note 普通本地/网页条目直接复用 cacheIdentity；网页播放页解析换了 URL
///       时，用原始地址还原条目身份，供流代理接上原缓存目录。
QString cacheIdentityForItem(const MediaItem &item, const QUrl &preResolutionUrl)
{
    if (preResolutionUrl.isEmpty() || preResolutionUrl == item.url)
        return cacheIdentity(item);
    return cacheIdentity(itemWithCacheAlias(item, preResolutionUrl));
}

/// @brief 返回可优先复用的完整缓存正文路径；只按当前条目的身份查一次。
/// @param item 媒体条目。
/// @return 身份匹配、大小等于记录总字节且文件存在时返回路径，否则返回空。
/// @note 覆盖 HLS：HlsCacheBuilder 会把分片合并成无后缀 MP4 正文。
QString completeFileForItemExact(const MediaItem &item)
{
    const bool hls = item.online && isHlsUrl(preferredPlaybackUrl(item));
    // HLS 播放列表本身不是文件，但 HlsCacheBuilder 会把它合并转封装成
    // 无后缀的 MP4 正文，所以“完整缓存”查询必须覆盖 HLS。
    if (!isCacheable(item) && !hls)
        return QString();
    if (!hls)
        adoptLegacyCache(item);
    const QString path = filePathForItem(item);
    State state;
    if (!readState(path, &state) || state.totalBytes <= 0
        || state.identity != cacheIdentity(item)) {
        return QString();
    }
    const qint64 size = fileSize(path);
    if (size <= 0 || size != state.totalBytes)
        return QString();
    return path;
}

/// @brief 返回可优先复用的完整缓存正文路径。
/// @param item 媒体条目。
/// @param preResolutionUrl 网页播放页解析前的原始地址，可为空。
/// @return 身份匹配、大小等于记录总字节且文件存在时返回路径，否则返回空。
/// @note 播放页解析会把 `item.url` 换成真实媒体直链，但后台缓存是按原始
///       条目身份写入的。先按当前条目查，未命中再按原始地址查一次，避免
///       “缓存已经 100%，重播/下载却重新回源”的身份漂移。
QString completeFileForItem(const MediaItem &item, const QUrl &preResolutionUrl)
{
    const QString exact = completeFileForItemExact(item);
    if (!exact.isEmpty() || preResolutionUrl.isEmpty()
        || preResolutionUrl == item.url) {
        return exact;
    }
    const QString original =
        completeFileForItemExact(itemWithCacheAlias(item, preResolutionUrl));
    if (!original.isEmpty()) {
        MVP_LOG_INFO(lcMediaCache) << "按解析前地址命中完整播放缓存"
                                   << item.displayName() << original;
    }
    return original;
}

/// @brief 返回可继续续写的部分缓存正文路径；只按当前条目身份查一次。
/// @param item 媒体条目。
/// @return 文件存在、身份匹配且尚未达到记录总字节时返回路径，否则返回空。
QString partialFileForItemExact(const MediaItem &item)
{
    if (!isCacheable(item))
        return QString();
    adoptLegacyCache(item);
    const QString path = filePathForItem(item);
    const qint64 size = fileSize(path);
    if (size <= 0)
        return QString();

    State state;
    if (readState(path, &state)) {
        if (state.identity != cacheIdentity(item))
            return QString();
        if (state.totalBytes > 0 && size >= state.totalBytes)
            return QString();
    }
    return path;
}

/// @brief 返回可继续续写的部分缓存正文路径。
/// @param item 媒体条目。
/// @param preResolutionUrl 网页播放页解析前的原始地址，可为空。
/// @return 文件存在、身份匹配且尚未达到记录总字节时返回路径，否则返回空。
QString partialFileForItem(const MediaItem &item, const QUrl &preResolutionUrl)
{
    const QString exact = partialFileForItemExact(item);
    if (!exact.isEmpty() || preResolutionUrl.isEmpty()
        || preResolutionUrl == item.url) {
        return exact;
    }
    return partialFileForItemExact(itemWithCacheAlias(item, preResolutionUrl));
}

/// @brief 读取 HLS 视频轨续传现场；只按当前条目身份查一次。
/// @param item 在线影视条目。
/// @param seed 输出种子信息，必须非空。
/// @return 有可用前缀且指纹完整时返回 true。
/// @note 只读取 `.video.resume.json`；独立音轨不参与，因为下载任务自己会按
///       目标播放列表重新拉取音视频，不能把播放缓存的音轨结构硬塞给它。
bool hlsTrackSeedForItemExact(const MediaItem &item, HlsTrackSeed *seed)
{
    if (seed == nullptr || !item.online || item.type != MediaType::Video)
        return false;
    *seed = HlsTrackSeed();

    const QString bodyPath = filePathForItem(item);
    if (bodyPath.isEmpty())
        return false;
    const QFileInfo bodyInfo(bodyPath);
    const QString cacheRoot = QDir::cleanPath(rootDir());
    const QString bodyDir = QDir::cleanPath(bodyInfo.absolutePath());
    if (bodyDir != cacheRoot && !bodyDir.startsWith(cacheRoot + QLatin1Char('/')))
        return false;

    QFile stateFile(bodyPath + QStringLiteral(".video.resume.json"));
    if (!stateFile.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(stateFile.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;
    const QJsonObject object = document.object();
    if (object.value(QStringLiteral("version")).toInt(-1) != 1)
        return false;

    const QString targetPath = object.value(QStringLiteral("targetPath")).toString();
    const qint64 checkpointBytes =
        qMax<qint64>(0, object.value(QStringLiteral("bytesWritten")).toVariant().toLongLong());
    const int segmentIndex = object.value(QStringLiteral("segmentIndex")).toInt(0);
    const int segmentCount = object.value(QStringLiteral("segmentCount")).toInt(-1);
    const QString fingerprint = object.value(QStringLiteral("fingerprint")).toString();
    const bool completed = object.value(QStringLiteral("completed")).toBool(false);
    if (checkpointBytes <= 0 || segmentIndex <= 0 || fingerprint.isEmpty())
        return false;

    // targetPath 必须仍在同一个条目缓存目录内，避免续传状态被篡改成任意路径。
    const QString trackPath =
        targetPath.isEmpty() ? bodyPath + QStringLiteral(".video") : targetPath;
    const QString trackDir = QDir::cleanPath(QFileInfo(trackPath).absolutePath());
    if (trackDir != bodyDir)
        return false;

    QStringList candidates;
    if (completed)
        candidates.append(trackPath);
    else
        candidates.append(trackPath + QStringLiteral(".mvpdownload"));
    candidates.append(trackPath);
    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (!info.exists() || !info.isFile() || info.size() < checkpointBytes)
            continue;
        seed->bodyPath = bodyPath;
        seed->trackPath = trackPath;
        seed->dataPath = info.absoluteFilePath();
        seed->bytes = checkpointBytes;
        seed->segmentIndex = segmentIndex;
        seed->segmentCount = segmentCount;
        seed->fingerprint = fingerprint;
        seed->completed = completed;
        MVP_LOG_INFO(lcMediaCache) << "读取到 HLS 视频轨续传现场" << seed->dataPath
                                   << checkpointBytes << segmentIndex << segmentCount;
        return true;
    }
    return false;
}

/// @brief 读取 HLS 视频轨续传现场；当前身份未命中时按解析前地址重查。
/// @param item 在线影视条目。
/// @param seed 输出种子信息，必须非空。
/// @param preResolutionUrl 网页播放页解析前的原始地址，可为空。
/// @return 有可用前缀且指纹完整时返回 true。
bool hlsTrackSeedForItem(const MediaItem &item, HlsTrackSeed *seed,
                         const QUrl &preResolutionUrl)
{
    if (hlsTrackSeedForItemExact(item, seed))
        return true;
    if (preResolutionUrl.isEmpty() || preResolutionUrl == item.url)
        return false;
    return hlsTrackSeedForItemExact(itemWithCacheAlias(item, preResolutionUrl), seed);
}

} // namespace MediaCache
