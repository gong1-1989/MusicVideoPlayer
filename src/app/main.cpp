/// @file main.cpp
/// @brief 程序入口：统一日志、单实例锁与激活、主题、启动页和主窗口。
#include "ui/MainWindow.h"
#include "ui/ThemeManager.h"

#include "app/CrashReporter.h"
#include "platform/WindowsIntegration.h"
#include "storage/StoragePaths.h"
#include "update/UpdateCache.h"
#include "util/Logging.h"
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
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QProcess>
#include <QScreen>
#include <QSplashScreen>
#include <QStyleFactory>
#include <QSysInfo>
#include <QThread>
#include <QTimer>

namespace {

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
        MVP_LOG_WARNING(lcApp) << "发现未完成的更新标记，但程序目录和 Data/update 都缺少"
                   << "更新助手，无法自动回滚：" << marker;
        return false;
    }

    // 回滚可能覆盖本进程已加载的 Qt/MinGW DLL，不能在主程序内部同步执行。
    // 先复制到 Data/update，拉起独立助手，由它等待本进程退出后再回滚。
    if (!QDir().mkpath(updateDir)) {
        MVP_LOG_WARNING(lcApp) << "无法创建更新工作目录，跳过自动回滚：" << updateDir;
        return false;
    }
    const QString runUpdater =
        QDir(updateDir).filePath(QStringLiteral("mvp_updater_recover_%1.exe")
                                     .arg(QCoreApplication::applicationPid()));
    if (!QFile::copy(sourceUpdater, runUpdater)) {
        MVP_LOG_WARNING(lcApp) << "无法复制更新助手到临时目录，跳过自动回滚";
        return false;
    }

    const QStringList arguments = {
        QStringLiteral("--recover"), appDir,
        QStringLiteral("--wait-pid"),
        QString::number(QCoreApplication::applicationPid()),
        QStringLiteral("--silent")};
    if (!QProcess::startDetached(runUpdater, arguments, appDir)) {
        MVP_LOG_WARNING(lcApp) << "无法启动更新助手执行回滚";
        return false;
    }
    MVP_LOG_INFO(lcApp) << "检测到未完成的更新，退出主程序并交给更新助手回滚";
    return true;
}

/// 启动兜底清理：更新助手成功后会删本次下载包，但会保留一份回退备份，
/// 这里只扫历史残留——更旧的备份、比当前版本旧的版本目录、残留分片。
/// 只删比当前版本旧的版本目录，保留当前/更高版本，避免误删已下载待安装的包。
/// 失败只写警告，不阻塞启动。
void cleanupUpdateCacheOnStartup()
{
    // 恢复失败（例如 mvp_updater.exe 缺失）时标记会留在磁盘上；此时
    // backup/ 和 job.txt 是下一次恢复的唯一依据，启动清理绝不能把它们
    // 当成普通缓存删掉，否则半安装目录将永久无法回滚。
    if (UpdateCache::hasInterruptedUpdate()) {
        MVP_LOG_WARNING(lcApp) << "检测到未完成更新，跳过启动更新缓存清理";
        return;
    }
    const QString currentVersion = QCoreApplication::applicationVersion();
    const int versions = UpdateCache::removeObsoleteVersions(currentVersion);
    // 回退备份必须留最新一份：更新助手安装完只保留 1 份备份给“回退到上一版本”，
    // 启动清理再按 0 份裁剪会把刚生成的备份删掉，设置页就永远提示没有可回退版本。
    const int backups = UpdateCache::pruneBackups(1);
    const int stale = UpdateCache::removeStaleFiles();
    if (versions > 0 || backups > 0 || stale > 0) {
        MVP_LOG_INFO(lcApp) << "启动清理更新缓存：旧版本目录" << versions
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
        MVP_LOG_WARNING(lcApp) << "唤醒已有实例失败（第" << attempt + 1 << "次）："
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
    // 原生崩溃不会经过 Qt 日志刷新；先装独立的异常记录器，
    // 即使 QApplication 构造阶段崩溃也能留下异常码和转储。
    CrashReporter::install();
    // AppUserModelID 必须在 QApplication 之前固定，否则任务栏按钮和跳转列表
    // 会被归到 Qt 默认进程标识，最近文件也无法关联到本应用。
    WindowsIntegration::setProcessAppUserModelId();
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayer"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayer"));
    QCoreApplication::setApplicationVersion(QString::fromLatin1(MVP_VERSION));
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/app-icon.png")));

    // 先安装统一日志处理器，但暂时只写 stderr；拿到单实例锁后再创建本次启动的
    // 独立日志文件，避免第二实例和第一实例并发写同一个文件。
    Logging::install();

    // “右键 → 打开方式”传入的文件路径；拿到锁失败时要转交给已运行实例。
    const QStringList startupFiles = localFilesFromArguments();

    if (!QDir().mkpath(StoragePaths::dataDir())) {
        MVP_LOG_ERROR(lcApp) << "无法创建数据目录，程序退出：" << StoragePaths::dataDir();
        return 1;
    }

    // 单实例锁必须在任何窗口/存储初始化之前拿到；两个实例各自全量读、全量写
    // playlists.json/downloads.json/sources.json，后退出者会覆盖先退出者的修改。
    QLockFile instanceLock(StoragePaths::dataFile(QStringLiteral("MusicVideoPlayer.lock")));
    if (!instanceLock.tryLock(0)) {
        // 第二实例不打开日志文件，避免和第一实例并发写同一个文件；
        // bootstrap 处理器会把这些信息写到 stderr。
        MVP_LOG_WARNING(lcApp) << "单实例锁已被占用，数据目录：" << StoragePaths::dataDir();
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

    // 拿到单实例锁后才创建本次启动的独立日志文件；旧文件只按时间保留，
    // 单个会话不再按大小切分。
    Logging::attachFile(
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("log")),
        StoragePaths::dataFile(QStringLiteral("log")));
    qAddPostRoutine(Logging::flush);
    MVP_LOG_INFO(lcApp) << "日志会话开始：版本=" << QCoreApplication::applicationVersion()
                        << "进程=" << QCoreApplication::applicationPid()
                        << "级别=" << Logging::levelName(Logging::minimumLevel())
                        << "日志文件=" << Logging::currentLogPath()
                        << "数据目录=" << StoragePaths::dataDir()
                        << "操作系统=" << QSysInfo::prettyProductName()
                        << "Qt=" << qVersion();
    MVP_LOG_INFO(lcApp) << "单实例锁已获取，数据目录：" << StoragePaths::dataDir()
                        << "激活服务名：" << activationServerName();

    if (recoverInterruptedUpdate()) {
        Logging::flush();
        return 0;
    }

    cleanupUpdateCacheOnStartup();

    // 播放缓存由用户直接管理，不再启动时按容量/条数自动淘汰。

    // 即使没有新日志，也按秒把 INFO/DEBUG 缓冲落盘，方便现场实时看日志。
    QTimer logFlushTimer;
    QObject::connect(&logFlushTimer, &QTimer::timeout, &app, [] { Logging::flush(); });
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
        MVP_LOG_INFO(lcApp) << "单实例激活服务已监听：" << activationServerName();
    else
        MVP_LOG_WARNING(lcApp) << "单实例激活服务启动失败：" << activationServer.errorString()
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

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [] {
        MVP_LOG_INFO(lcApp) << "程序退出，准备刷新日志";
        Logging::flush();
    });
    return app.exec();
}
