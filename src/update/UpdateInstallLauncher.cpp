#include "update/UpdateInstallLauncher.h"

#include "storage/StoragePaths.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>
#include <QStringList>

namespace {

QString updaterPath()
{
    return QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("mvp_updater.exe"));
}

QString jobText(const UpdateManifest &manifest, const QString &packagePath,
                const QString &targetDir, const QString &appPath, qint64 pid)
{
    // 固定一行一个键值，值里允许出现 '='，按第一个 '=' 切分；Windows 路径
    // 不含换行，因此不需要再引入一个 JSON 解析器给原生更新助手。
    QStringList lines;
    lines << QStringLiteral("version=%1").arg(manifest.version);
    lines << QStringLiteral("pid=%1").arg(pid);
    lines << QStringLiteral("package=%1").arg(packagePath);
    lines << QStringLiteral("sha256=%1").arg(manifest.package.sha256);
    lines << QStringLiteral("target=%1").arg(targetDir);
    lines << QStringLiteral("app=%1").arg(appPath);
    lines << QStringLiteral("restart=1");
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

} // namespace

bool UpdateInstallLauncher::updaterAvailable()
{
    return QFileInfo(updaterPath()).isFile();
}

bool UpdateInstallLauncher::launch(const UpdateManifest &manifest,
                                   const QString &packagePath, QString *error)
{
    if (error != nullptr)
        error->clear();

    const QString sourceUpdater = updaterPath();
    if (!QFileInfo(sourceUpdater).isFile()) {
        if (error != nullptr) {
            *error = QStringLiteral("程序目录缺少 mvp_updater.exe，无法自动安装。"
                                    "请使用完整发布包覆盖安装。");
        }
        return false;
    }
    if (!QFileInfo(packagePath).isFile()) {
        if (error != nullptr)
            *error = QStringLiteral("安装包不存在：%1").arg(packagePath);
        return false;
    }

    const QString targetDir = QCoreApplication::applicationDirPath();
    const QString updateDir = QDir(StoragePaths::dataDir()).filePath(QStringLiteral("update"));
    if (!QDir().mkpath(updateDir)) {
        if (error != nullptr)
            *error = QStringLiteral("无法创建更新工作目录：%1").arg(updateDir);
        return false;
    }

    // 更新助手不能从程序目录直接运行：发布包里可能包含新版 mvp_updater.exe，
    // 运行中的 exe 无法被覆盖。先复制到 Data/update 再启动。
    const QString runUpdater = QDir(updateDir).filePath(QStringLiteral("mvp_updater_run.exe"));
    QFile::remove(runUpdater);
    if (!QFile::copy(sourceUpdater, runUpdater)) {
        if (error != nullptr)
            *error = QStringLiteral("无法复制更新助手到临时目录");
        return false;
    }

    const QString jobPath = QDir(updateDir).filePath(QStringLiteral("job.txt"));
    QSaveFile job(jobPath);
    if (!job.open(QIODevice::WriteOnly)) {
        if (error != nullptr)
            *error = QStringLiteral("无法写入更新任务文件：%1").arg(job.errorString());
        return false;
    }
    const QByteArray text = jobText(manifest, packagePath, targetDir,
                                    QCoreApplication::applicationFilePath(),
                                    QCoreApplication::applicationPid()).toUtf8();
    if (job.write(text) != text.size() || !job.commit()) {
        if (error != nullptr)
            *error = QStringLiteral("更新任务文件写入失败：%1").arg(job.errorString());
        return false;
    }

    const QStringList arguments = {QStringLiteral("--job"), jobPath};
    if (!QProcess::startDetached(runUpdater, arguments, updateDir)) {
        if (error != nullptr)
            *error = QStringLiteral("无法启动更新助手");
        return false;
    }
    return true;
}
