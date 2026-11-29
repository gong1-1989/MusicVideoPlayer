/// @file main.cpp
/// @brief 程序入口：日志落盘与轮转、单实例锁与激活、主题、启动页和主窗口。
#include "ui/MainWindow.h"
#include "ui/ThemeManager.h"

#include "storage/StoragePaths.h"
#include "update/UpdateCache.h"
#include "Version.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLinearGradient>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QMutex>
#include <QMutexLocker>
#include <QPainter>
#include <QPixmap>
#include <QProcess>
#include <QScreen>
#include <QSplashScreen>
#include <QStyleFactory>
#include <QThread>
#include <QTimer>

namespace {

QMutex g_logMutex;
QFile *g_logFile = nullptr;
QString g_logPath;
int g_writesSinceCheck = 0;
qint64 g_unflushedBytes = 0;
qint64 g_lastOpenAttemptMs = 0;
QElapsedTimer g_lastFlush;
constexpr qint64 kMaxLogBytes = 8LL * 1024 * 1024;
constexpr int kRotateCheckEvery = 512;
/// INFO/DEBUG 最多攒这么久或这么多字节再落盘；WARN/ERROR 仍然立即 flush。
constexpr int kFlushIntervalMs = 250;
constexpr qint64 kFlushBytes = 64LL * 1024;

/// 日志只保留当前文件 + 一个 .1 备份，避免长期运行把磁盘写满。
/// 轮转失败时保持原文件继续追加，不因为日志问题影响主流程。
/// @brief 轮转日志：当前文件改名为 .1，旧 .1 先移到 .old 再清理。
/// @param path 当前日志路径。
/// @return 轮转成功返回 true；备份改名失败时保持原文件可继续追加。
bool rotateLog(const QString &path)
{
    const QString backup = path + QStringLiteral(".1");
    const QString stale = backup + QStringLiteral(".old");
    // 先把旧备份挪到临时名，避免“先删旧备份再 rename”在第二步失败时
    // 连最后一份可用日志也丢掉；current→.1 失败时再把旧 .1 放回去。
    QFile::remove(stale);
    const bool hadBackup = QFile::exists(backup);
    if (hadBackup && !QFile::rename(backup, stale))
        return false;
    if (!QFile::rename(path, backup)) {
        if (hadBackup)
            QFile::rename(stale, backup);
        return false;
    }
    if (hadBackup)
        QFile::remove(stale);
    return true;
}

/// @brief 全局 Qt 消息处理器：格式化后写入程序目录 log/，并同步输出到 stderr。
/// @param type 消息级别。
/// @param context 源码文件与行号上下文。
/// @param message 消息正文。
/// @note 格式化在锁外完成；WARN 及以上立即 flush，INFO/DEBUG 按 250ms 或 64KB 批量落盘；
///       文件达到 8MB 后轮转，保留一个 .1 备份。日志目录不可写时每 5 秒才重试一次。
void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    const char *level = "INFO";
    bool urgent = false;
    switch (type) {
    case QtDebugMsg:
        level = "DEBUG";
        break;
    case QtInfoMsg:
        level = "INFO";
        break;
    case QtWarningMsg:
        level = "WARN";
        urgent = true;
        break;
    case QtCriticalMsg:
        level = "ERROR";
        urgent = true;
        break;
    case QtFatalMsg:
        level = "FATAL";
        urgent = true;
        break;
    }

    // 格式化在锁外完成，锁只保护文件句柄和轮转状态，网络线程不必排队拼字符串。
    QString line = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    line += QStringLiteral(" [") + QLatin1String(level) + QStringLiteral("] ");
    line += message;
    if (context.file != nullptr) {
        line += QStringLiteral(" (") + QString::fromUtf8(context.file)
              + QLatin1Char(':') + QString::number(context.line) + QLatin1Char(')');
    }
    line += QLatin1Char('\n');
    const QByteArray utf8 = line.toUtf8();

    {
        QMutexLocker locker(&g_logMutex);

        if (g_logFile == nullptr) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            // 日志路径不可写时不要每条日志都尝试打开；5 秒重试一次即可。
            if (now - g_lastOpenAttemptMs >= 5000) {
                g_lastOpenAttemptMs = now;

                // 日志统一放在程序目录下的 log/，便于便携部署与现场取证
                const QString appDir = QCoreApplication::applicationDirPath();
                const QString localDir = QDir(appDir).filePath(QStringLiteral("log"));
                QDir().mkpath(localDir);
                const QString localPath =
                    QDir(localDir).filePath(QStringLiteral("MusicVideoPlayer.log"));

                if (QFileInfo(localPath).size() >= kMaxLogBytes)
                    rotateLog(localPath);

                g_logFile = new QFile(localPath);
                if (!g_logFile->open(QIODevice::WriteOnly | QIODevice::Append
                                     | QIODevice::Text)) {
                    fprintf(stderr, "日志文件打开失败：%s\n", qPrintable(localPath));
                    delete g_logFile;
                    g_logFile = nullptr;
                } else {
                    g_logPath = localPath;
                }
                g_lastFlush.start();
            }
        }

        if (g_logFile != nullptr && g_logFile->isOpen() && !g_logPath.isEmpty()) {
            g_logFile->write(utf8);
            g_unflushedBytes += utf8.size();
            ++g_writesSinceCheck;

            // 长会话里也要检查轮转；先 flush 再按真实文件大小判断，避免缓冲把大小算小。
            bool rotateCheck = g_writesSinceCheck >= kRotateCheckEvery;
            if (rotateCheck) {
                g_writesSinceCheck = 0;
                if (g_logFile->size() + g_unflushedBytes >= kMaxLogBytes) {
                    g_logFile->flush();
                    g_unflushedBytes = 0;
                    g_logFile->close();
                    // 轮转失败就继续用原文件追加，不丢日志
                    rotateLog(g_logPath);
                    g_logFile->setFileName(g_logPath);
                    if (!g_logFile->open(QIODevice::WriteOnly | QIODevice::Append
                                         | QIODevice::Text)) {
                        // 重新打开失败时不能留下“句柄存在但已关闭”的假状态：
                        // 否则后续写入全部进入 isOpen()==false 分支，且再也不会重试。
                        fprintf(stderr, "日志轮转后打开失败：%s\n", qPrintable(g_logPath));
                        delete g_logFile;
                        g_logFile = nullptr;
                        g_logPath.clear();
                        g_unflushedBytes = 0;
                        g_lastOpenAttemptMs = QDateTime::currentMSecsSinceEpoch();
                    }
                }
            }

            if (g_logFile == nullptr || !g_logFile->isOpen())
                return;

            // WARN 及以上立即落盘；INFO/DEBUG 按时间或字节批量 flush，避免每个分片回调同步磁盘写。
            if (urgent || g_unflushedBytes >= kFlushBytes
                || g_lastFlush.elapsed() >= kFlushIntervalMs) {
                g_logFile->flush();
                g_unflushedBytes = 0;
                g_lastFlush.restart();
            }
        }
    }

    fprintf(stderr, "%s", line.toLocal8Bit().constData());
}

/// 退出前把 INFO/DEBUG 缓冲落盘；句柄是静态的、进程退出时不会被析构。
/// @brief 退出前把 INFO/DEBUG 缓冲落盘（静态句柄不会在进程退出时自动析构）。
void flushLogFile()
{
    QMutexLocker locker(&g_logMutex);
    if (g_logFile != nullptr && g_logFile->isOpen()) {
        g_logFile->flush();
        g_unflushedBytes = 0;
    }
}

/// 上次更新在替换文件阶段中断时，启动阶段交给更新助手按备份回滚。
/// 必须在单实例锁之后、主窗口构造之前执行；失败只写日志，不阻塞启动。
/// @return true 表示已拉起回滚助手，当前进程应立即退出，让助手替换文件。
bool recoverInterruptedUpdate()
{
    const QString marker =
        StoragePaths::dataFile(QStringLiteral("update/inprogress.txt"));
    if (!QFileInfo::exists(marker))
        return false;

    const QString appDir = QCoreApplication::applicationDirPath();
    const QString updateDir = StoragePaths::dataFile(QStringLiteral("update"));

    // 正常安装会在 Data/update 留一份更新助手副本；优先用它回滚，避免
    // 程序目录里的 mvp_updater.exe 正好是本次被替换/删除的对象。
    const QString runCopy =
        QDir(updateDir).filePath(QStringLiteral("mvp_updater_run.exe"));
    QString sourceUpdater = QFileInfo(runCopy).isFile()
                                ? runCopy
                                : QDir(appDir).filePath(QStringLiteral("mvp_updater.exe"));
    if (!QFileInfo(sourceUpdater).isFile()) {
        qWarning() << "发现未完成的更新标记，但程序目录和 Data/update 都缺少"
                   << "更新助手，无法自动回滚：" << marker;
        return false;
    }

    // 回滚可能覆盖本进程已加载的 Qt/MinGW DLL，不能在主程序内部同步执行。
    // 先复制到 Data/update，拉起独立助手，由它等待本进程退出后再回滚。
    if (!QDir().mkpath(updateDir)) {
        qWarning() << "无法创建更新工作目录，跳过自动回滚：" << updateDir;
        return false;
    }
    const QString runUpdater =
        QDir(updateDir).filePath(QStringLiteral("mvp_updater_recover_%1.exe")
                                     .arg(QCoreApplication::applicationPid()));
    if (!QFile::copy(sourceUpdater, runUpdater)) {
        qWarning() << "无法复制更新助手到临时目录，跳过自动回滚";
        return false;
    }

    const QStringList arguments = {
        QStringLiteral("--recover"), appDir,
        QStringLiteral("--wait-pid"),
        QString::number(QCoreApplication::applicationPid()),
        QStringLiteral("--silent")};
    if (!QProcess::startDetached(runUpdater, arguments, appDir)) {
        qWarning() << "无法启动更新助手执行回滚";
        return false;
    }
    qInfo() << "检测到未完成的更新，退出主程序并交给更新助手回滚";
    return true;
}

/// 启动兜底清理：更新助手成功后会删本次包和旧备份，这里再扫一遍历史残留。
/// 只删比当前版本旧的版本目录，保留当前/更高版本，避免误删已下载待安装的包。
/// 失败只写警告，不阻塞启动。
void cleanupUpdateCacheOnStartup()
{
    const QString currentVersion = QCoreApplication::applicationVersion();
    const int versions = UpdateCache::removeObsoleteVersions(currentVersion);
    const int backups = UpdateCache::pruneBackups(0);
    const int stale = UpdateCache::removeStaleFiles();
    if (versions > 0 || backups > 0 || stale > 0) {
        qInfo() << "启动清理更新缓存：旧版本目录" << versions
                << "个，旧备份" << backups << "份，残留文件" << stale
                << "个，当前占用" << UpdateCache::bytes() << "字节";
    }
}

/// 同一 Data 目录只允许一个写者；不同便携目录/测试目录互不干扰。
/// @brief 生成本地激活服务名：同一 Data 目录对应同一服务名。
/// @return 形如 MusicVideoPlayer-activate-<16 位十六进制摘要> 的服务名。
QString activationServerName()
{
    const QByteArray digest =
        QCryptographicHash::hash(StoragePaths::dataDir().toUtf8(), QCryptographicHash::Sha256)
            .toHex()
            .left(16);
    return QStringLiteral("MusicVideoPlayer-activate-") + QString::fromLatin1(digest);
}

/// @brief 从启动参数中挑出真实存在的本地文件。
/// @note Windows“打开方式”会把文件绝对路径放在 argv[1..]；过滤开关项，
///       避免把 --recover 等内部参数误当媒体文件。
QStringList localFilesFromArguments()
{
    QStringList files;
    const QStringList args = QCoreApplication::arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString arg = args.at(i).trimmed();
        if (arg.isEmpty() || arg.startsWith(QLatin1Char('-')))
            continue;
        const QFileInfo info(arg);
        if (info.isFile())
            files.append(info.absoluteFilePath());
    }
    return files;
}

/// @brief 第二实例发给已运行实例的单实例消息。
/// @note 空文件列表保持旧的 "activate" 纯文本兼容；带文件时用 JSON，
///       路径中的空格、中文和换行都由 JSON 转义，不依赖分隔符。
QByteArray activationPayload(const QStringList &files)
{
    if (files.isEmpty())
        return QByteArrayLiteral("activate");

    QJsonArray array;
    for (const QString &file : files)
        array.append(file);
    QJsonObject object;
    object.insert(QStringLiteral("action"), QStringLiteral("open"));
    object.insert(QStringLiteral("files"), array);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

/// @brief 通过本地套接字唤醒已运行实例，最多重试 4 次、每次 500ms。
/// @param files 需要交给已运行实例的本地文件；为空时只激活窗口。
/// @return 成功发送激活消息返回 true。
bool notifyRunningInstance(const QStringList &files)
{
    const QByteArray payload = activationPayload(files);
    QLocalSocket socket;
    for (int attempt = 0; attempt < 4; ++attempt) {
        socket.connectToServer(activationServerName());
        if (socket.waitForConnected(500)) {
            socket.write(payload);
            socket.flush();
            socket.waitForBytesWritten(500);
            socket.disconnectFromServer();
            return true;
        }
        qWarning() << "唤醒已有实例失败（第" << attempt + 1 << "次）："
                   << socket.errorString() << "服务名：" << activationServerName();
        socket.abort();
        QThread::msleep(150);
    }
    return false;
}

/// 启动页：中间是应用图标，下面带名称、加载提示和一条流动进度光带。
/// 用代码绘制而不是额外图片，主题/版本变化时只需改这一处。
/// @brief 绘制启动页位图。
/// @param phase 动画帧序号，控制加载点数量与光带位置。
/// @return 560×320 的启动页位图。
QPixmap splashPixmap(int phase)
{
    const int width = 560;
    const int height = 320;
    QPixmap pixmap(width, height);
    pixmap.fill(Qt::transparent);

    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing, true);

    const QRectF card(10.0, 10.0, width - 20.0, height - 20.0);
    QLinearGradient background(card.topLeft(), card.bottomRight());
    background.setColorAt(0.0, QColor(12, 18, 40));
    background.setColorAt(0.55, QColor(18, 24, 58));
    background.setColorAt(1.0, QColor(32, 22, 72));
    painter.setPen(QPen(QColor(116, 146, 255, 90), 1.0));
    painter.setBrush(background);
    painter.drawRoundedRect(card, 24.0, 24.0);

    // 图标背后的冷色光晕，让深色卡片不至于像一块纯黑底。
    const QPointF iconCenter(width / 2.0, 104.0);
    QRadialGradient glow(iconCenter, 92.0);
    glow.setColorAt(0.0, QColor(92, 124, 255, 90));
    glow.setColorAt(1.0, QColor(92, 124, 255, 0));
    painter.setPen(Qt::NoPen);
    painter.setBrush(glow);
    painter.drawEllipse(iconCenter, 92.0, 92.0);

    const QRectF iconRect(iconCenter.x() - 52.0, iconCenter.y() - 52.0, 104.0, 104.0);
    QIcon(QStringLiteral(":/icons/app-icon.png"))
        .paint(&painter, iconRect.toRect(), Qt::AlignCenter, QIcon::Normal, QIcon::Off);

    QFont titleFont = painter.font();
    titleFont.setPixelSize(26);
    titleFont.setBold(true);
    painter.setFont(titleFont);
    painter.setPen(QColor(241, 246, 255));
    painter.drawText(QRectF(0.0, 166.0, width, 34.0), Qt::AlignCenter,
                     QStringLiteral("MusicVideoPlayer"));

    QFont subtitleFont = painter.font();
    subtitleFont.setPixelSize(13);
    subtitleFont.setBold(false);
    painter.setFont(subtitleFont);
    painter.setPen(QColor(170, 186, 224));
    const int dots = phase % 4;
    painter.drawText(QRectF(0.0, 204.0, width, 24.0), Qt::AlignCenter,
                     QStringLiteral("正在加载播放引擎") + QString(dots, QLatin1Char('.')));

    QFont versionFont = painter.font();
    versionFont.setPixelSize(11);
    painter.setFont(versionFont);
    painter.setPen(QColor(126, 142, 184));
    painter.drawText(QRectF(0.0, 236.0, width, 20.0), Qt::AlignCenter,
                     QStringLiteral("v%1").arg(QCoreApplication::applicationVersion()));

    // 流动光带：12 帧循环，不依赖第三方动画库。
    const qreal barWidth = 300.0;
    const qreal barHeight = 4.0;
    const qreal barLeft = (width - barWidth) / 2.0;
    const qreal barTop = height - 44.0;
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(255, 255, 255, 18));
    painter.drawRoundedRect(QRectF(barLeft, barTop, barWidth, barHeight), 2.0, 2.0);

    const qreal segment = 72.0;
    const qreal travel = barWidth - segment;
    const qreal start = barLeft + travel * ((phase % 12) / 11.0);
    QLinearGradient sweep(start, 0.0, start + segment, 0.0);
    sweep.setColorAt(0.0, QColor(96, 180, 255, 0));
    sweep.setColorAt(0.45, QColor(96, 180, 255, 210));
    sweep.setColorAt(0.7, QColor(168, 126, 255, 220));
    sweep.setColorAt(1.0, QColor(168, 126, 255, 0));
    painter.setBrush(sweep);
    painter.drawRoundedRect(QRectF(start, barTop, segment, barHeight), 2.0, 2.0);

    return pixmap;
}

} // namespace

/// @brief 程序入口：初始化应用元信息、数据目录、单实例锁、日志、主题、激活服务、
///        启动页与主窗口，最后进入事件循环。
/// @return 进程退出码；数据目录创建失败返回 1，检测到已有实例返回 0。
int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayer"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayer"));
    QCoreApplication::setApplicationVersion(QString::fromLatin1(MVP_VERSION));
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/app-icon.png")));

    QLoggingCategory::setFilterRules(QStringLiteral("mvp.*.debug=false"));

    // “右键 → 打开方式”传入的文件路径；拿到锁失败时要转交给已运行实例。
    const QStringList startupFiles = localFilesFromArguments();

    if (!QDir().mkpath(StoragePaths::dataDir())) {
        fprintf(stderr, "无法创建数据目录，程序退出：%s\n",
                qPrintable(StoragePaths::dataDir()));
        return 1;
    }

    // 单实例锁必须在任何窗口/存储初始化之前拿到；两个实例各自全量读、全量写
    // playlists.json/downloads.json/sources.json，后退出者会覆盖先退出者的修改。
    QLockFile instanceLock(StoragePaths::dataFile(QStringLiteral("MusicVideoPlayer.lock")));
    if (!instanceLock.tryLock(0)) {
        // 第二实例不安装日志 handler，避免和第一实例并发写同一个日志文件。
        fprintf(stderr, "单实例锁已被占用，数据目录：%s\n",
                qPrintable(StoragePaths::dataDir()));
        if (!notifyRunningInstance(startupFiles)
            && QGuiApplication::platformName() != QLatin1String("offscreen")) {
            QMessageBox::information(
                nullptr, QObject::tr("MusicVideoPlayer 已在运行"),
                QObject::tr("检测到另一个实例正在使用同一数据目录。\n\n"
                            "请从任务栏切换到已运行的窗口；如果窗口没有出现，"
                            "请先结束旧的 MusicVideoPlayer 进程再启动。"));
        }
        return 0;
    }

    qInstallMessageHandler(messageHandler);
    qAddPostRoutine(flushLogFile);
    qInfo() << "单实例锁已获取，数据目录：" << StoragePaths::dataDir()
            << "激活服务名：" << activationServerName();

    if (recoverInterruptedUpdate()) {
        flushLogFile();
        return 0;
    }

    cleanupUpdateCacheOnStartup();

    // 播放缓存由用户直接管理，不再启动时按容量/条数自动淘汰。

    // 即使没有新日志，也按秒把 INFO/DEBUG 缓冲落盘，方便现场实时看日志。
    QTimer logFlushTimer;
    QObject::connect(&logFlushTimer, &QTimer::timeout, &app, [] { flushLogFile(); });
    logFlushTimer.start(1000);

    // Fusion 对样式表的支持最完整，Windows 原生风格会覆盖掉部分 QSS 效果
    QApplication::setStyle(QStyleFactory::create(QStringLiteral("Fusion")));

    // 主题来自系统设置，样式表在资源里；加载失败保留 Fusion 默认外观
    ThemeManager::instance().applySaved();

    // 第二实例带锁失败后通过本地套接字唤醒已有窗口；服务端先于窗口构造监听，
    // 避免主窗口加载慢时第二实例误判“无法唤醒”而弹出模态提示。
    MainWindow *mainWindow = nullptr;
    // 主窗口构造完成前到达的“打开方式”请求先排队，构造完再一起导入。
    QStringList pendingOpenFiles;
    QLocalServer activationServer;
    QLocalServer::removeServer(activationServerName());
    if (activationServer.listen(activationServerName()))
        qInfo() << "单实例激活服务已监听：" << activationServerName();
    else
        qWarning() << "单实例激活服务启动失败：" << activationServer.errorString()
                   << "服务名：" << activationServerName();
    QObject::connect(&activationServer, &QLocalServer::newConnection, &app, [&] {
        while (activationServer.hasPendingConnections()) {
            QLocalSocket *socket = activationServer.nextPendingConnection();
            if (socket == nullptr)
                break;
            // 本地套接字不保证 newConnection 时数据已经到齐；短等一次再读，
            // 避免把带文件路径的 JSON 消息截成空包。
            if (socket->bytesAvailable() == 0)
                socket->waitForReadyRead(400);
            const QByteArray payload = socket->readAll();
            QStringList files;
            if (!payload.isEmpty()) {
                QJsonParseError parseError;
                const QJsonDocument document =
                    QJsonDocument::fromJson(payload, &parseError);
                if (parseError.error == QJsonParseError::NoError
                    && document.isObject()) {
                    const QJsonObject object = document.object();
                    if (object.value(QStringLiteral("action")).toString()
                        == QLatin1String("open")) {
                        const QJsonArray array =
                            object.value(QStringLiteral("files")).toArray();
                        for (const QJsonValue &value : array) {
                            if (value.isString() && !value.toString().isEmpty())
                                files.append(value.toString());
                        }
                    }
                }
            }
            socket->disconnectFromServer();
            socket->deleteLater();
            if (mainWindow != nullptr) {
                mainWindow->showNormal();
                mainWindow->raise();
                mainWindow->activateWindow();
                if (!files.isEmpty())
                    mainWindow->openLocalFiles(files);
            } else if (!files.isEmpty()) {
                pendingOpenFiles.append(files);
            }
        }
    });

    // 主窗口构造前先亮出启动页：窗口初始化包含源注册、播放列表恢复和
    // 网络代理启动，冷启动时不应只看到一段空白。
    QSplashScreen splash(splashPixmap(0));
    splash.setAttribute(Qt::WA_TranslucentBackground);
    splash.setWindowFlag(Qt::WindowStaysOnTopHint, true);
    QElapsedTimer splashClock;
    splashClock.start();
    splash.show();
    app.processEvents();

    int splashPhase = 1;
    QTimer splashTimer;
    QObject::connect(&splashTimer, &QTimer::timeout, &app, [&] {
        splash.setPixmap(splashPixmap(splashPhase++));
        splash.raise();
    });
    splashTimer.start(140);

    MainWindow window;
    mainWindow = &window;
    window.show();
    // 构造很快的机器上，启动页否则只会闪几十毫秒，看起来像没出现。
    // 保留至少 0.9 秒展示时间，同时继续处理事件让流动光带保持动画。
    constexpr int kMinSplashMs = 900;
    while (splashClock.elapsed() < kMinSplashMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(10);
    }
    splash.finish(&window);
    splashTimer.stop();
    // 启动页收起后再导入，避免“打开方式”的播放状态被启动遮罩挡住；
    // pendingOpenFiles 覆盖启动早期第二实例在窗口构造前到达的请求。
    QStringList filesToOpen = startupFiles;
    filesToOpen.append(pendingOpenFiles);
    if (!filesToOpen.isEmpty())
        window.openLocalFiles(filesToOpen);
    return app.exec();
}
