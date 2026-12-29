/// @file UpdateCache.cpp
/// @brief 更新缓存的统计、版本目录/备份保留与清理实现。
#include "update/UpdateCache.h"

#include "storage/StoragePaths.h"
#include "util/Logging.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QRegularExpression>

Q_LOGGING_CATEGORY(lcUpdateCache, "mvp.update.cache")

namespace {

QString updateDir()
{
    return StoragePaths::dataFile(QStringLiteral("update"));
}

bool isVersionName(const QString &name)
{
    static const QRegularExpression pattern(QStringLiteral("^\\d+(?:\\.\\d+)*$"));
    return pattern.match(name).hasMatch();
}

bool isOlderVersion(const QString &name, const QString &currentVersion)
{
    if (!isVersionName(name) || !isVersionName(currentVersion))
        return false;

    const QStringList candidate = name.split(QLatin1Char('.'));
    const QStringList current = currentVersion.split(QLatin1Char('.'));
    const int count = qMax(candidate.size(), current.size());
    for (int i = 0; i < count; ++i) {
        const int a = i < candidate.size() ? candidate.at(i).toInt() : 0;
        const int b = i < current.size() ? current.at(i).toInt() : 0;
        if (a != b)
            return a < b;
    }
    return false;
}

QString backupDirPath()
{
    return QDir(updateDir()).filePath(QStringLiteral("backup"));
}

/// 递归统计单个目录的占用；目录不存在返回 0。
qint64 directoryBytes(const QString &dirPath)
{
    QDirIterator it(dirPath, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    qint64 total = 0;
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    return total;
}

} // namespace

namespace UpdateCache {

qint64 bytes()
{
    const QDir root(updateDir());
    if (!root.exists())
        return 0;

    qint64 total = 0;
    QDirIterator it(root.absolutePath(), QDir::Files | QDir::Hidden,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
    }
    MVP_LOG_DEBUG(lcUpdateCache) << "更新缓存占用" << total;
    return total;
}

qint64 packageBytes()
{
    const QDir root(updateDir());
    if (!root.exists())
        return 0;
    // 只扣掉回退备份；下载包、旧版本目录、job/日志、.part 都算“可清理的下载残留”。
    const qint64 total = qMax<qint64>(0, bytes() - backupBytes());
    MVP_LOG_DEBUG(lcUpdateCache) << "更新下载包与残留占用" << total;
    return total;
}

qint64 backupBytes()
{
    const QString dir = backupDirPath();
    if (!QFileInfo::exists(dir))
        return 0;
    return directoryBytes(dir);
}

bool hasInterruptedUpdate()
{
    return QFileInfo::exists(QDir(updateDir()).filePath(QStringLiteral("inprogress.txt")));
}

qint64 clearPackages()
{
    if (hasInterruptedUpdate()) {
        // 半安装状态下 backup/ 与 job.txt 是回滚依据，不能当普通缓存清掉。
        MVP_LOG_WARNING(lcUpdateCache) << "检测到未完成更新，拒绝清理下载包";
        return 0;
    }
    QDir root(updateDir());
    if (!root.exists())
        return 0;
    const qint64 before = packageBytes();
    MVP_LOG_INFO(lcUpdateCache) << "开始清理更新下载包与残留" << before;

    const QFileInfoList entries = root.entryInfoList(
        QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &entry : entries) {
        const QString name = entry.fileName();
        if (entry.isDir()) {
            // 只删版本包目录；backup/ 归更新助手管，这里一律跳过。
            if (name != QLatin1String("backup") && isVersionName(name)) {
                if (!QDir(entry.absoluteFilePath()).removeRecursively())
                    MVP_LOG_WARNING(lcUpdateCache) << "更新包目录删除失败"
                                                    << entry.absoluteFilePath();
            }
            continue;
        }
        if (name == QLatin1String("job.txt") || name == QLatin1String("updater.log")
            || name == QLatin1String("updater.log.1")) {
            if (!QFile::remove(entry.absoluteFilePath()))
                MVP_LOG_WARNING(lcUpdateCache) << "更新缓存文件删除失败"
                                                << entry.absoluteFilePath();
        }
    }

    // 未完成下载的 .part 可能散落在版本目录之外，单独递归扫一遍。
    QDirIterator it(root.absolutePath(), {QStringLiteral("*.part")}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString part = it.next();
        if (!QFile::remove(part))
            MVP_LOG_WARNING(lcUpdateCache) << "未完成更新包删除失败" << part;
    }

    const qint64 freed = qMax<qint64>(0, before - packageBytes());
    MVP_LOG_INFO(lcUpdateCache) << "更新下载包清理完成" << freed;
    return freed;
}

qint64 removeBackups()
{
    if (hasInterruptedUpdate()) {
        MVP_LOG_WARNING(lcUpdateCache) << "检测到未完成更新，拒绝删除回退备份";
        return 0;
    }
    const QString dir = backupDirPath();
    if (!QFileInfo::exists(dir))
        return 0;
    const qint64 before = directoryBytes(dir);
    if (!QDir(dir).removeRecursively()) {
        MVP_LOG_WARNING(lcUpdateCache) << "回退备份删除失败" << dir;
        return 0;
    }
    MVP_LOG_INFO(lcUpdateCache) << "回退备份删除完成" << before;
    return before;
}

int removeObsoleteVersions(const QString &currentVersion)
{
    if (hasInterruptedUpdate())
        return 0;
    QDir root(updateDir());
    if (!root.exists())
        return 0;

    int removed = 0;
    const QFileInfoList dirs =
        root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &dir : dirs) {
        const QString name = dir.fileName();
        if (name == QLatin1String("backup") || !isOlderVersion(name, currentVersion))
            continue;
        if (QDir(dir.absoluteFilePath()).removeRecursively())
            ++removed;
        else
            MVP_LOG_WARNING(lcUpdateCache) << "旧版本目录删除失败" << dir.absoluteFilePath();
    }
    MVP_LOG_INFO(lcUpdateCache) << "清理旧版本更新包完成" << currentVersion << removed;
    return removed;
}

QString latestBackupName()
{
    if (hasInterruptedUpdate())
        return QString();
    QDir backupDir(QDir(updateDir()).filePath(QStringLiteral("backup")));
    if (!backupDir.exists())
        return QString();

    QString name;
    const QFileInfoList dirs =
        backupDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &dir : dirs) {
        if (name.isEmpty() || dir.fileName() > name)
            name = dir.fileName();
    }
    return name;
}

QString latestBackupVersion()
{
    const QString name = latestBackupName();
    if (name.isEmpty())
        return QString();
    // 目录名是“版本-YYYYMMDD-HHMMSS”，版本号本身不含 '-'，取第一段即可。
    return name.section(QLatin1Char('-'), 0, 0);
}

int removeStaleFiles()
{
    if (hasInterruptedUpdate())
        return 0;
    QDir root(updateDir());
    if (!root.exists())
        return 0;

    int removed = 0;
    const QString jobPath = root.filePath(QStringLiteral("job.txt"));
    if (QFile::remove(jobPath))
        ++removed;
    else if (QFileInfo::exists(jobPath))
        MVP_LOG_WARNING(lcUpdateCache) << "更新任务文件删除失败" << jobPath;

    const QFileInfoList recoverCopies = root.entryInfoList(
        {QStringLiteral("mvp_updater_recover_*.exe")},
        QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &file : recoverCopies) {
        if (QFile::remove(file.absoluteFilePath()))
            ++removed;
        else
            MVP_LOG_WARNING(lcUpdateCache) << "更新助手恢复副本删除失败"
                                            << file.absoluteFilePath();
    }

    QDirIterator it(root.absolutePath(), {QStringLiteral("*.part")}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString part = it.next();
        if (QFile::remove(part))
            ++removed;
        else
            MVP_LOG_WARNING(lcUpdateCache) << "残留更新分片删除失败" << part;
    }
    MVP_LOG_INFO(lcUpdateCache) << "清理更新残留文件完成" << removed;
    return removed;
}

} // namespace UpdateCache
