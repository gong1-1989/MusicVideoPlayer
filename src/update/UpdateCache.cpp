/// @file UpdateCache.cpp
/// @brief 更新缓存的统计、版本目录/备份保留与清理实现。
#include "update/UpdateCache.h"

#include "storage/StoragePaths.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <functional>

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
    return total;
}

qint64 clearAll()
{
    const qint64 before = bytes();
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
            if (name == QLatin1String("backup") || isVersionName(name))
                QDir(entry.absoluteFilePath()).removeRecursively();
            continue;
        }
        if (name == QLatin1String("job.txt") || name == QLatin1String("updater.log")
            || name == QLatin1String("updater.log.1")) {
            QFile::remove(entry.absoluteFilePath());
        }
    }

    // 未完成下载的 .part 可能散落在版本目录之外，单独递归扫一遍。
    QDirIterator it(root.absolutePath(), {QStringLiteral("*.part")}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext())
        QFile::remove(it.next());

    return qMax<qint64>(0, before - bytes());
}

int removeObsoleteVersions(const QString &currentVersion)
{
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
    }
    return removed;
}

int pruneBackups(int keep)
{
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
    }
    return removed;
}

int removeStaleFiles()
{
    QDir root(updateDir());
    if (!root.exists())
        return 0;

    int removed = 0;
    if (QFile::remove(root.filePath(QStringLiteral("job.txt"))))
        ++removed;

    const QFileInfoList recoverCopies = root.entryInfoList(
        {QStringLiteral("mvp_updater_recover_*.exe")},
        QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &file : recoverCopies) {
        if (QFile::remove(file.absoluteFilePath()))
            ++removed;
    }

    QDirIterator it(root.absolutePath(), {QStringLiteral("*.part")}, QDir::Files,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (QFile::remove(it.next()))
            ++removed;
    }
    return removed;
}

} // namespace UpdateCache
