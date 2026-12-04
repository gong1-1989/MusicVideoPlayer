#include "cache/HlsPreloadIndex.h"
#include "util/Logging.h"

#include "media/MediaItem.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QMutexLocker>
#include <QSaveFile>

Q_LOGGING_CATEGORY(lcPreloadIndex, "mvp.cache.preloadindex")

namespace {

QByteArray entryPayload(const QString &identity, const HlsPreloadEntry &entry)
{
    QByteArray range = entry.range.trimmed();
    if (range.compare("bytes=0-", Qt::CaseInsensitive) == 0)
        range.clear();
    QJsonObject object;
    object.insert(QStringLiteral("i"), identity);
    object.insert(QStringLiteral("u"), entry.url.toString(QUrl::FullyEncoded));
    object.insert(QStringLiteral("r"), QString::fromLatin1(range.toBase64()));
    object.insert(QStringLiteral("p"), entry.filePath);
    object.insert(QStringLiteral("o"), QString::number(entry.offset));
    object.insert(QStringLiteral("s"), QString::number(entry.size));
    object.insert(QStringLiteral("t"), QString::fromLatin1(entry.contentType));
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}

} // namespace

HlsPreloadIndex &HlsPreloadIndex::instance()
{
    static HlsPreloadIndex index;
    return index;
}

QByteArray HlsPreloadIndex::normalizeRange(const QByteArray &range)
{
    const QByteArray trimmed = range.trimmed();
    // 普通 HLS 分片播放器通常带 `bytes=0-`；后台缓存记录的是整段无 Range。
    // 两者必须命中同一条索引，否则缓存好的分片仍会被当成未命中。
    if (trimmed.compare("bytes=0-", Qt::CaseInsensitive) == 0)
        return {};
    return trimmed;
}

QString HlsPreloadIndex::keyFor(const QString &identity, const QUrl &url, const QByteArray &range)
{
    // CDN 直链会轮换 token/sign/expire；后端缓存与播放器拿到的签名往往不是
    // 同一份。索引键只保留真正区分分片的稳定参数，否则已缓存前缀永远
    // 查不中，播放仍会回源。
    return identity + QLatin1Char('|') + identityUrlWithoutVolatileQuery(url)
           + QLatin1Char('|') + QString::fromLatin1(normalizeRange(range).toBase64());
}

bool HlsPreloadIndex::fileHasSlice(const QString &path, qint64 offset, qint64 size)
{
    if (path.isEmpty() || offset < 0 || size <= 0)
        return false;
    const QFileInfo info(path);
    return info.exists() && info.size() >= offset + size;
}

QString HlsPreloadIndex::alternatePath(const QString &path)
{
    if (path.endsWith(QLatin1String(".mvpdownload"), Qt::CaseInsensitive))
        return path.left(path.size() - int(QStringLiteral(".mvpdownload").size()));
    return path + QStringLiteral(".mvpdownload");
}

void HlsPreloadIndex::openJournal(const QString &path)
{
    QMutexLocker lock(&m_mutex);
    m_slices.clear();
    m_journalPath = path;
    if (path.isEmpty())
        return;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        // 索引文件不存在是正常情况；存在却打不开才是磁盘/权限异常。
        if (QFileInfo::exists(path))
            MVP_LOG_WARNING(lcPreloadIndex) << "HLS 预加载索引无法读取：" << path
                                             << file.errorString();
        return;
    }
    int malformed = 0;
    while (!file.atEnd()) {
        const QByteArray line = file.readLine().trimmed();
        if (line.isEmpty())
            continue;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(line, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()) {
            ++malformed;
            continue;
        }
        const QJsonObject object = document.object();
        const QString identity = object.value(QStringLiteral("i")).toString();
        const QString url = object.value(QStringLiteral("u")).toString();
        const QString filePath = object.value(QStringLiteral("p")).toString();
        const qint64 offset = object.value(QStringLiteral("o")).toVariant().toLongLong();
        const qint64 size = object.value(QStringLiteral("s")).toVariant().toLongLong();
        if (identity.isEmpty() || url.isEmpty() || filePath.isEmpty() || offset < 0 || size <= 0) {
            ++malformed;
            continue;
        }
        HlsPreloadSlice slice;
        slice.filePath = filePath;
        slice.offset = offset;
        slice.size = size;
        slice.contentType = object.value(QStringLiteral("t")).toString().toLatin1();
        const QUrl parsed(url);
        const QByteArray range =
            QByteArray::fromBase64(object.value(QStringLiteral("r")).toString().toLatin1());
        // 索引项只保留规范化的上游 Range；`bytes=0-` 是整段资源，不能当作
        // 非零源偏移去构造 206。
        slice.range = normalizeRange(range);
        if (parsed.isValid())
            m_slices.insert(keyFor(identity, parsed, range), slice);
    }
    if (malformed > 0) {
        // 单行损坏不应阻塞其余索引，但必须让诊断日志知道有截断/损坏。
        MVP_LOG_WARNING(lcPreloadIndex) << "HLS 预加载索引存在损坏行，已跳过"
                                        << malformed << "行：" << path;
    }
}

void HlsPreloadIndex::record(const QString &identity, const HlsPreloadEntry &entry)
{
    recordMany(identity, QList<HlsPreloadEntry>{entry});
}

void HlsPreloadIndex::recordMany(const QString &identity, const QList<HlsPreloadEntry> &entries)
{
    if (identity.isEmpty() || entries.isEmpty())
        return;

    QMutexLocker lock(&m_mutex);
    QByteArray payload;
    for (const HlsPreloadEntry &entry : entries) {
        if (!entry.url.isValid() || entry.filePath.isEmpty() || entry.offset < 0 || entry.size <= 0)
            continue;
        HlsPreloadSlice slice;
        slice.filePath = entry.filePath;
        slice.offset = entry.offset;
        slice.size = entry.size;
        slice.contentType = entry.contentType;
        slice.range = normalizeRange(entry.range);
        m_slices.insert(keyFor(identity, entry.url, entry.range), slice);
        payload += entryPayload(identity, entry);
    }
    if (payload.isEmpty() || m_journalPath.isEmpty())
        return;

    const QString parent = QFileInfo(m_journalPath).absolutePath();
    if (!QDir().mkpath(parent)) {
        // 没有索引目录只影响下次续播命中，不能丢已下载分片，但必须可诊断。
        MVP_LOG_WARNING(lcPreloadIndex) << "HLS 预加载索引目录创建失败：" << parent;
        return;
    }
    QFile file(m_journalPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        MVP_LOG_WARNING(lcPreloadIndex) << "HLS 预加载索引无法追加：" << m_journalPath
                                        << file.errorString();
        return;
    }
    if (file.write(payload) != payload.size()) {
        MVP_LOG_WARNING(lcPreloadIndex) << "HLS 预加载索引追加不完整：" << m_journalPath;
    }
}

void HlsPreloadIndex::clearTrack(const QString &targetPath)
{
    QString base = targetPath.trimmed();
    if (base.endsWith(QLatin1String(".mvpdownload"), Qt::CaseInsensitive))
        base.chop(int(QStringLiteral(".mvpdownload").size()));
    if (base.isEmpty())
        return;
    const QString partial = base + QStringLiteral(".mvpdownload");

    QMutexLocker lock(&m_mutex);
    for (auto it = m_slices.begin(); it != m_slices.end();) {
        const QString path = it.value().filePath;
        if (path == base || path == partial)
            it = m_slices.erase(it);
        else
            ++it;
    }
    if (m_journalPath.isEmpty())
        return;

    // 日志是视频/音轨共用的；重写时只删除目标轨道的行，另一条轨道仍可续用。
    QFile source(m_journalPath);
    if (!source.open(QIODevice::ReadOnly)) {
        if (QFileInfo::exists(m_journalPath))
            MVP_LOG_WARNING(lcPreloadIndex) << "清理 HLS 预加载索引时无法读取原文件："
                                             << m_journalPath << source.errorString();
        return;
    }
    QSaveFile target(m_journalPath);
    if (!target.open(QIODevice::WriteOnly | QIODevice::Text)) {
        MVP_LOG_WARNING(lcPreloadIndex) << "清理 HLS 预加载索引时无法写入：" << m_journalPath
                                        << target.errorString();
        return;
    }
    while (!source.atEnd()) {
        const QByteArray line = source.readLine();
        const QJsonDocument document = QJsonDocument::fromJson(line.trimmed());
        if (document.isObject()) {
            const QString path = document.object().value(QStringLiteral("p")).toString();
            if (path == base || path == partial)
                continue;
        }
        if (target.write(line) != line.size()) {
            // 重写短写必须放弃提交，保留原索引；否则会把另一条轨道也截断。
            target.cancelWriting();
            MVP_LOG_WARNING(lcPreloadIndex) << "重写 HLS 预加载索引不完整，已取消提交："
                                             << m_journalPath;
            return;
        }
    }
    source.close();
    if (!target.commit())
        MVP_LOG_WARNING(lcPreloadIndex) << "重写 HLS 预加载索引失败：" << m_journalPath;
}

bool HlsPreloadIndex::find(const QString &identity, const QUrl &url, const QByteArray &range,
                           HlsPreloadSlice *slice) const
{
    if (identity.isEmpty() || slice == nullptr || !url.isValid())
        return false;
    QMutexLocker lock(&m_mutex);
    auto it = m_slices.constFind(keyFor(identity, url, range));
    // 播放器可能把整段请求写成 `bytes=0-<终点>`（含探测用的小范围），
    // 而索引登记的是整片。只要从 0 开始且本地已有整片，就交给
    // serveFromCache 按客户端 Range 再切一次，避免为同一分片回源。
    if (it == m_slices.constEnd()) {
        const QByteArray normalized = normalizeRange(range);
        if (normalized.startsWith(QByteArrayLiteral("bytes=0-")))
            it = m_slices.constFind(keyFor(identity, url, QByteArray()));
    }
    if (it == m_slices.constEnd())
        return false;

    const HlsPreloadSlice stored = it.value();
    if (fileHasSlice(stored.filePath, stored.offset, stored.size)) {
        *slice = stored;
        return true;
    }
    // 下载任务先写 `.mvpdownload`，完成时才改名成 `.video/.audio`。索引可能
    // 在任一时点建立，读取时两种名字都试一次；文件不存在或长度不够就失败。
    const QString alternate = alternatePath(stored.filePath);
    if (fileHasSlice(alternate, stored.offset, stored.size)) {
        *slice = stored;
        slice->filePath = alternate;
        return true;
    }
    return false;
}

int HlsPreloadIndex::count(const QString &identity) const
{
    if (identity.isEmpty())
        return 0;
    QMutexLocker lock(&m_mutex);
    int total = 0;
    const QString prefix = identity + QLatin1Char('|');
    for (auto it = m_slices.constBegin(); it != m_slices.constEnd(); ++it) {
        if (it.key().startsWith(prefix))
            ++total;
    }
    return total;
}

int HlsPreloadIndex::countTrack(const QString &identity, const QString &targetPath) const
{
    if (identity.isEmpty())
        return 0;
    QString base = targetPath.trimmed();
    if (base.endsWith(QLatin1String(".mvpdownload"), Qt::CaseInsensitive))
        base.chop(int(QStringLiteral(".mvpdownload").size()));
    if (base.isEmpty())
        return 0;
    const QString partial = base + QStringLiteral(".mvpdownload");
    const QString prefix = identity + QLatin1Char('|');
    QMutexLocker lock(&m_mutex);
    int total = 0;
    for (auto it = m_slices.constBegin(); it != m_slices.constEnd(); ++it) {
        if (!it.key().startsWith(prefix))
            continue;
        if (it.value().filePath == base || it.value().filePath == partial)
            ++total;
    }
    return total;
}

void HlsPreloadIndex::clear()
{
    QMutexLocker lock(&m_mutex);
    m_slices.clear();
}
