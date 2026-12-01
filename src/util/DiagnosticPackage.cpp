/// @file DiagnosticPackage.cpp
/// @brief 诊断包收集与打包实现。
#include "util/DiagnosticPackage.h"

#include "util/Logging.h"
#include "util/ZipWriter.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSet>
#include <QVector>

namespace {

constexpr int kKeepLogs = 5;
constexpr int kKeepCrashTexts = 4;
constexpr int kKeepCrashDumps = 2;

QByteArray jsonBytes(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Indented);
}

/// @brief 按修改时间倒序取目录中的文件，最多 keep 个。
QVector<QFileInfo> newestFiles(const QString &dir, const QStringList &nameFilters, int keep)
{
    QVector<QFileInfo> files;
    QDir directory(dir);
    if (!directory.exists())
        return files;
    const QFileInfoList entries =
        directory.entryInfoList(nameFilters, QDir::Files | QDir::Readable, QDir::Time);
    for (const QFileInfo &entry : entries) {
        if (files.size() >= keep)
            break;
        files.append(entry);
    }
    return files;
}

QString uniqueEntryName(const QString &prefix, const QString &fileName,
                        QSet<QString> *used)
{
    const QString base = prefix + QLatin1Char('/') + fileName;
    QString name = base;
    int suffix = 2;
    while (used->contains(name)) {
        name = QStringLiteral("%1/%2-%3").arg(prefix, QString::number(suffix), fileName);
        ++suffix;
    }
    used->insert(name);
    return name;
}

bool addText(ZipWriter *writer, const QString &entryName, const QByteArray &content,
             QString *error)
{
    if (writer->addData(entryName, content))
        return true;
    if (error != nullptr)
        *error = writer->errorString();
    return false;
}

} // namespace

bool exportDiagnosticPackage(const QString &targetPath, const QString &logDir,
                             const QStringList &crashDirs, const QJsonObject &summary,
                             const QJsonObject &settings, const QJsonObject &playback,
                             const QJsonObject &cache, QString *error)
{
    if (error != nullptr)
        error->clear();
    if (targetPath.trimmed().isEmpty()) {
        if (error != nullptr)
            *error = QStringLiteral("诊断包路径为空");
        return false;
    }

    ZipWriter writer(targetPath);
    QSet<QString> usedNames;

    const QVector<QFileInfo> logs =
        logDir.isEmpty() ? QVector<QFileInfo>()
                         : newestFiles(logDir, {QStringLiteral("*.log")}, kKeepLogs);
    for (const QFileInfo &log : logs) {
        const QString entry = uniqueEntryName(QStringLiteral("logs"), log.fileName(), &usedNames);
        if (!writer.addFile(entry, log.absoluteFilePath())) {
            if (error != nullptr)
                *error = writer.errorString();
            return false;
        }
    }

    // 崩溃文本和 dump 分开保留：文本小且信息密度高，dump 只带最近两份，
    // 避免几十个历史转储把诊断包撑到不可发送。
    QSet<QString> seenCrash;
    int textCount = 0;
    int dumpCount = 0;
    for (const QString &crashDir : crashDirs) {
        QDir directory(crashDir);
        if (!directory.exists())
            continue;
        const QFileInfoList entries = directory.entryInfoList(
            {QStringLiteral("*.txt"), QStringLiteral("*.dmp")}, QDir::Files | QDir::Readable,
            QDir::Time);
        for (const QFileInfo &entry : entries) {
            const QString path = entry.absoluteFilePath();
            if (seenCrash.contains(path))
                continue;
            const bool dump = entry.suffix().compare(QStringLiteral("dmp"), Qt::CaseInsensitive) == 0;
            if (dump && dumpCount >= kKeepCrashDumps)
                continue;
            if (!dump && textCount >= kKeepCrashTexts)
                continue;
            seenCrash.insert(path);
            const QString name = uniqueEntryName(QStringLiteral("crash"), entry.fileName(), &usedNames);
            if (!writer.addFile(name, path)) {
                if (error != nullptr)
                    *error = writer.errorString();
                return false;
            }
            if (dump)
                ++dumpCount;
            else
                ++textCount;
        }
    }

    QJsonObject manifest = summary;
    manifest.insert(QStringLiteral("logFiles"), static_cast<int>(logs.size()));
    manifest.insert(QStringLiteral("crashTexts"), textCount);
    manifest.insert(QStringLiteral("crashDumps"), dumpCount);
    if (!addText(&writer, QStringLiteral("summary.json"), jsonBytes(manifest), error)
        || !addText(&writer, QStringLiteral("settings.json"), jsonBytes(settings), error)
        || !addText(&writer, QStringLiteral("playback.json"), jsonBytes(playback), error)
        || !addText(&writer, QStringLiteral("cache-summary.json"), jsonBytes(cache), error)) {
        return false;
    }

    const QByteArray readme = QStringLiteral(
        "MusicVideoPlayer 诊断包\n"
        "\n"
        "包含：\n"
        "- logs/：最近的运行日志（当前日志 + 历史日志，最多 5 份）\n"
        "- crash/：崩溃文本与最近的 minidump（文本最多 4 份，dump 最多 2 份）\n"
        "- summary.json：版本、系统、时间和包内文件数量\n"
        "- settings.json：脱敏后的设置快照（不含播放列表、搜索历史、解析器命令/参数）\n"
        "- playback.json：当前播放条目、线路（已脱敏）、媒体元数据与缓存命中摘要\n"
        "- cache-summary.json：缓存条目数量、未完成缓存数量和总体积\n"
        "\n"
        "隐私说明：\n"
        "直链 URL 只保留协议、主机和路径，查询参数与片段会被移除；"
        "Cookie、Referer、token 和本地下载目录不会写入本包。\n"
        "如果仍包含敏感信息，请在发送前用文本编辑器检查 logs/ 与 *.json。\n")
                                     .toUtf8();
    if (!addText(&writer, QStringLiteral("README.txt"), readme, error))
        return false;

    if (!writer.close()) {
        if (error != nullptr)
            *error = writer.errorString();
        return false;
    }
    MVP_LOG_INFO(lcApp) << "诊断包已导出" << targetPath << "日志" << logs.size()
                        << "崩溃文本" << textCount << "dump" << dumpCount;
    return true;
}
