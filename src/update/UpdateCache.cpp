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

#include <algorithm>
#include <functional>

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

bool hasInterruptedUpdate()
{
    return QFileInfo::exists(QDir(updateDir()).filePath(QStringLiteral("inprogress.txt")));
}

qint64 clearAll()
{
    if (hasInterruptedUpdate()) {
        // 半安装状态下 backup/ 与 job.txt 是回滚依据，不能当普通缓存清掉。
        MVP_LOG_WARNING(lcUpdateCache) << "检测到未完成更新，拒绝清空更新缓存";
        return 0;
    }
    const qint64 before = bytes();
    MVP_LOG_INFO(lcUpdateCache) << "开始清空更新缓存" << before;
    QDir root(updateDir());
    if (!root.exists())
        return 0;

    const QFileInfoList entries = root.entryInfoList(
        QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &entry : entries) {
        const QString name = entry.fileName();
        if (entry.isDir()) {
            // 版本包目录与回退备份都可以整体删除；更新助手临时副本不在这里，
            // 但即便同目录也保留，避免删掉正在运行/待恢复的助手。
            if (name == QLatin1String("backup") || isVersionName(name)) {
                if (!QDir(entry.absoluteFilePath()).removeRecursively())
                    MVP_LOG_WARNING(lcUpdateCache) << "更新缓存目录删除失败"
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

    const qint64 freed = qMax<qint64>(0, before - bytes());
    MVP_LOG_INFO(lcUpdateCache) << "更新缓存清空完成" << freed;
    return freed;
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

int pruneBackups(int keep)
{
    if (hasInterruptedUpdate())
        return 0;
    QDir backupDir(QDir(updateDir()).filePath(QStringLiteral("backup")));
    if (!backupDir.exists())
        return 0;

    QStringList names;
    const QFileInfoList dirs =
        backupDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo &dir : dirs)
        names.append(dir.fileName());
    if (names.size() <= qMax(0, keep))
        return 0;

    // 目录名是“版本-YYYYMMDD-HHMMSS”，按字符串倒序即最新在前。
    std::sort(names.begin(), names.end(), std::greater<QString>());
    int removed = 0;
    for (int i = qMax(0, keep); i < names.size(); ++i) {
        if (QDir(backupDir.filePath(names.at(i))).removeRecursively())
            ++removed;
        else
            MVP_LOG_WARNING(lcUpdateCache) << "旧更新备份删除失败"
                                            << backupDir.filePath(names.at(i));
    }
    MVP_LOG_INFO(lcUpdateCache) << "裁剪更新备份完成" << keep << removed;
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
