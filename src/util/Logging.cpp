#include "util/Logging.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QThread>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <utility>

Q_LOGGING_CATEGORY(lcApp, "mvp.app")

namespace {

constexpr int kKeepLogFiles = 10;
constexpr int kFlushIntervalMs = 250;
constexpr qint64 kFlushBytes = 64LL * 1024;

QMutex g_mutex;
QFile *g_logFile = nullptr;
QString g_logPath;
qint64 g_unflushedBytes = 0;
QElapsedTimer g_lastFlush;
bool g_installed = false;
std::atomic<int> g_minimumLevel{static_cast<int>(Logging::Level::Info)};

/// @brief 日志文件写入/刷新失败后停用文件日志，并只在 stderr 留一条提示。
/// @note 不能在 QLoggingCategory 内递归写日志，否则再次进入同一处理器。
void disableLogFile(const char *reason)
{
    const QByteArray error = QByteArray("日志文件已停用：") + reason + '\n';
    std::fwrite(error.constData(), 1, static_cast<size_t>(error.size()), stderr);
    if (g_logFile != nullptr) {
        g_logFile->close();
        delete g_logFile;
        g_logFile = nullptr;
    }
    g_logPath.clear();
    g_unflushedBytes = 0;
}

QString moduleForCategory(const QString &category)
{
    static const QHash<QString, QString> modules = {
        {QStringLiteral("mvp.app"), QStringLiteral("启动")},
        {QStringLiteral("mvp.storage"), QStringLiteral("存储路径")},
        {QStringLiteral("mvp.player"), QStringLiteral("播放器")},
        {QStringLiteral("mvp.store"), QStringLiteral("播放列表存储")},
        {QStringLiteral("mvp.playlist"), QStringLiteral("播放列表")},
        {QStringLiteral("mvp.window"), QStringLiteral("主窗口")},
        {QStringLiteral("mvp.windows"), QStringLiteral("Windows 集成")},
        {QStringLiteral("mvp.settings"), QStringLiteral("设置")},
        {QStringLiteral("mvp.secret"), QStringLiteral("凭据")},
        {QStringLiteral("mvp.stream"), QStringLiteral("流代理")},
        {QStringLiteral("mvp.hls.cache"), QStringLiteral("HLS 缓存")},
        {QStringLiteral("mvp.cache.hls.coordinator"), QStringLiteral("HLS 缓存调度")},
        {QStringLiteral("mvp.hls.playlist"), QStringLiteral("HLS 列表")},
        {QStringLiteral("mvp.cache"), QStringLiteral("缓存")},
        {QStringLiteral("mvp.cache.io"), QStringLiteral("缓存后台 I/O")},
        {QStringLiteral("mvp.cache.media"), QStringLiteral("播放缓存")},
        {QStringLiteral("mvp.cache.lyrics"), QStringLiteral("歌词缓存")},
        {QStringLiteral("mvp.cache.manifest"), QStringLiteral("缓存清单")},
        {QStringLiteral("mvp.cache.subtitle"), QStringLiteral("字幕缓存")},
        {QStringLiteral("mvp.cache.preloadindex"), QStringLiteral("预加载索引")},
        {QStringLiteral("mvp.linecenter"), QStringLiteral("线路中心")},
        {QStringLiteral("mvp.linecenter.dialog"), QStringLiteral("线路中心面板")},
        {QStringLiteral("mvp.download"), QStringLiteral("下载")},
        {QStringLiteral("mvp.download.manager"), QStringLiteral("下载管理")},
        {QStringLiteral("mvp.download.remux"), QStringLiteral("转封装")},
        {QStringLiteral("mvp.lyrics"), QStringLiteral("歌词")},
        {QStringLiteral("mvp.lyrics.download"), QStringLiteral("歌词下载")},
        {QStringLiteral("mvp.lyrics.ui"), QStringLiteral("歌词界面")},
        {QStringLiteral("mvp.net"), QStringLiteral("网络")},
        {QStringLiteral("mvp.net.policy"), QStringLiteral("网络策略")},
        {QStringLiteral("mvp.net.mapper"), QStringLiteral("配置映射")},
        {QStringLiteral("mvp.net.provider"), QStringLiteral("搜索源")},
        {QStringLiteral("mvp.net.external"), QStringLiteral("外部解析器")},
        {QStringLiteral("mvp.net.webvideo"), QStringLiteral("网页解析")},
    {QStringLiteral("mvp.net.musicweb"), QStringLiteral("音乐网页源")},
        {QStringLiteral("mvp.net.netease.playlist"), QStringLiteral("歌单发现")},
        {QStringLiteral("mvp.net.netease.tracks"), QStringLiteral("歌单曲目")},
        {QStringLiteral("mvp.net.page"), QStringLiteral("播放页解析")},
        {QStringLiteral("mvp.net.probe"), QStringLiteral("源探查")},
        {QStringLiteral("mvp.net.probewords"), QStringLiteral("探测词典")},
        {QStringLiteral("mvp.search"), QStringLiteral("搜索")},
        {QStringLiteral("mvp.sources"), QStringLiteral("源注册")},
        {QStringLiteral("mvp.sources.package"), QStringLiteral("源配置包")},
        {QStringLiteral("mvp.providers"), QStringLiteral("内容插件")},
        {QStringLiteral("mvp.update"), QStringLiteral("更新")},
        {QStringLiteral("mvp.update.session"), QStringLiteral("更新会话")},
        {QStringLiteral("mvp.update.install"), QStringLiteral("更新安装")},
        {QStringLiteral("mvp.update.cache"), QStringLiteral("更新缓存")},
        {QStringLiteral("mvp.audio"), QStringLiteral("音频分析")},
        {QStringLiteral("mvp.ui.theme"), QStringLiteral("主题")},
        {QStringLiteral("mvp.ui.icons"), QStringLiteral("界面图标")},
        {QStringLiteral("mvp.ui.musicvisual"), QStringLiteral("音乐可视化")},
        {QStringLiteral("mvp.ui.download"), QStringLiteral("下载界面")},
        {QStringLiteral("mvp.ui.search"), QStringLiteral("搜索界面")},
        {QStringLiteral("mvp.ui.playback"), QStringLiteral("播放界面")},
        {QStringLiteral("mvp.ui.settings"), QStringLiteral("设置界面")},
        {QStringLiteral("mvp.ui.sources"), QStringLiteral("源管理")},
        {QStringLiteral("mvp.screenwake"), QStringLiteral("屏幕唤醒")},
    };

    if (category.isEmpty() || category == QStringLiteral("default")
        || category == QStringLiteral("默认"))
        return QStringLiteral("Qt 内部");
    if (category.startsWith(QStringLiteral("qt.")) || category == QStringLiteral("qt"))
        return QStringLiteral("Qt 内部");
    return modules.value(category, QStringLiteral("其他"));
}

QString normalizedSourceFile(const QString &file)
{
    if (file.isEmpty())
        return QStringLiteral("未知位置");

    QString path = file;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    int sourcePos = path.indexOf(QStringLiteral("/src/"));
    if (sourcePos >= 0)
        return path.mid(sourcePos + 1);
    if (path.startsWith(QStringLiteral("src/")))
        return path;

    int testsPos = path.indexOf(QStringLiteral("/tests/"));
    if (testsPos >= 0)
        return path.mid(testsPos + 1);
    if (path.startsWith(QStringLiteral("tests/")))
        return path;

    return QFileInfo(path).fileName();
}

QString normalizedFunction(const QString &function)
{
    QString name = function;
    name.replace(QLatin1Char('\n'), QLatin1Char(' '));
    name.replace(QLatin1Char('\r'), QLatin1Char(' '));
    name = name.simplified();
    return name.isEmpty() ? QStringLiteral("未知函数") : name;
}

QString normalizedMessage(const QString &message)
{
    QString text = message;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char(' '));
    text.replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    text = text.trimmed();
    return text.isEmpty() ? QStringLiteral("（空信息）") : text;
}

QString normalizedThreadName()
{
    QThread *thread = QThread::currentThread();
    if (thread == nullptr)
        return QStringLiteral("主线程");

    const QString objectName = thread->objectName();
    if (objectName == QStringLiteral("StreamProxyThread"))
        return QStringLiteral("流转线程");
    if (objectName == QStringLiteral("AudioSpectrumAnalyzer"))
        return QStringLiteral("音频分析线程");

    const QCoreApplication *app = QCoreApplication::instance();
    if (app == nullptr || thread == app->thread())
        return QStringLiteral("主线程");
    if (!objectName.isEmpty())
        return objectName;
    return QStringLiteral("工作线程");
}

QString uniqueSessionPath(const QString &directory)
{
    const QDateTime now = QDateTime::currentDateTime();
    const qint64 pid = QCoreApplication::applicationPid();
    const QString base = Logging::sessionFileName(now, pid);
    const QString basePath = QDir(directory).filePath(base);
    if (!QFileInfo::exists(basePath))
        return basePath;

    const QString stem = base.left(base.size() - 4); // 去掉 ".log"
    for (int index = 1; index < 100; ++index) {
        const QString candidate =
            QDir(directory).filePath(stem + QStringLiteral("_%1.log").arg(index));
        if (!QFileInfo::exists(candidate))
            return candidate;
    }
    return QDir(directory).filePath(stem + QStringLiteral("_overflow.log"));
}

void writeInternal(Logging::Level level, const QString &message, const char *file,
                   int line, const char *function)
{
    Logging::Record record;
    record.timestamp = QDateTime::currentDateTime();
    record.level = level;
    record.category = QStringLiteral("mvp.app");
    record.file = QString::fromUtf8(file);
    record.line = line;
    record.function = QString::fromUtf8(function);
    record.thread = normalizedThreadName();
    record.message = message;

    const QByteArray utf8 = (Logging::formatRecord(record) + QLatin1Char('\n')).toUtf8();
    {
        QMutexLocker locker(&g_mutex);
        if (g_logFile != nullptr && g_logFile->isOpen()) {
            const qint64 written = g_logFile->write(utf8);
            if (written != utf8.size()) {
                disableLogFile("内部日志短写");
            } else if (!g_logFile->flush()) {
                disableLogFile("内部日志刷新失败");
            } else {
                g_unflushedBytes = 0;
            }
        }
    }
    std::fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stderr);
}

void writeLine(const QString &line, bool urgent)
{
    const QByteArray utf8 = (line + QLatin1Char('\n')).toUtf8();
    {
        QMutexLocker locker(&g_mutex);
        if (g_logFile != nullptr && g_logFile->isOpen()) {
            const qint64 written = g_logFile->write(utf8);
            if (written != utf8.size()) {
                // QFile::write() 允许短写；只判断 < 0 会漏掉截断日志。
                disableLogFile("日志文件短写");
            } else {
                g_unflushedBytes += written;
                if (!g_lastFlush.isValid())
                    g_lastFlush.start();
                if (urgent || g_unflushedBytes >= kFlushBytes
                    || g_lastFlush.elapsed() >= kFlushIntervalMs) {
                    if (!g_logFile->flush()) {
                        disableLogFile("日志文件刷新失败");
                    } else {
                        g_unflushedBytes = 0;
                        g_lastFlush.restart();
                    }
                }
            }
        }
    }
    std::fwrite(utf8.constData(), 1, static_cast<size_t>(utf8.size()), stderr);
}

void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    Logging::Level level = Logging::Level::Info;
    switch (type) {
    case QtDebugMsg:
        level = Logging::Level::Debug;
        break;
    case QtInfoMsg:
        level = Logging::Level::Info;
        break;
    case QtWarningMsg:
        level = Logging::Level::Warning;
        break;
    case QtCriticalMsg:
        level = Logging::Level::Error;
        break;
    case QtFatalMsg:
        level = Logging::Level::Fatal;
        break;
    }

    // 宏已经在调用点按分类过滤；这里再挡一次 Qt 内部和其他库的 DEBUG。
    if (level != Logging::Level::Fatal
        && static_cast<int>(level) < g_minimumLevel.load(std::memory_order_relaxed))
        return;

    Logging::Record record;
    record.timestamp = QDateTime::currentDateTime();
    record.level = level;
    record.category = context.category != nullptr ? QString::fromUtf8(context.category)
                                                   : QStringLiteral("默认");
    record.file = context.file != nullptr ? QString::fromUtf8(context.file) : QString();
    record.line = context.line;
    record.function = context.function != nullptr ? QString::fromUtf8(context.function)
                                                  : QString();
    record.thread = normalizedThreadName();
    record.message = message;

    writeLine(Logging::formatRecord(record), level >= Logging::Level::Warning);
}

bool parseLevel(const QString &text, Logging::Level *level)
{
    const QString value = text.trimmed().toLower();
    if (value.isEmpty())
        return false;
    if (value == QStringLiteral("调试") || value == QStringLiteral("debug")) {
        *level = Logging::Level::Debug;
        return true;
    }
    if (value == QStringLiteral("信息") || value == QStringLiteral("info")) {
        *level = Logging::Level::Info;
        return true;
    }
    if (value == QStringLiteral("警告") || value == QStringLiteral("warn")
        || value == QStringLiteral("warning")) {
        *level = Logging::Level::Warning;
        return true;
    }
    if (value == QStringLiteral("错误") || value == QStringLiteral("error")
        || value == QStringLiteral("critical")) {
        *level = Logging::Level::Error;
        return true;
    }
    if (value == QStringLiteral("致命") || value == QStringLiteral("fatal")) {
        *level = Logging::Level::Fatal;
        return true;
    }
    return false;
}

QString configuredLevelText()
{
    QString value = qEnvironmentVariable("MVP_LOG_LEVEL");
    const QStringList arguments = QCoreApplication::arguments();
    for (int i = 1; i < arguments.size(); ++i) {
        const QString argument = arguments.at(i);
        if (argument.startsWith(QStringLiteral("--log-level="))) {
            value = argument.mid(QStringLiteral("--log-level=").size());
        } else if (argument == QStringLiteral("--log-level") && i + 1 < arguments.size()) {
            value = arguments.at(i + 1);
            ++i;
        }
    }
    return value;
}

} // namespace

namespace Logging {

QString levelName(Level level)
{
    switch (level) {
    case Level::Debug:
        return QStringLiteral("调试");
    case Level::Info:
        return QStringLiteral("信息");
    case Level::Warning:
        return QStringLiteral("警告");
    case Level::Error:
        return QStringLiteral("错误");
    case Level::Fatal:
        return QStringLiteral("致命");
    }
    return QStringLiteral("信息");
}

QString moduleName(const QString &category)
{
    return moduleForCategory(category);
}

QString sourceLocation(const QString &file, int line, const QString &function)
{
    const QString source = normalizedSourceFile(file);
    if (source == QStringLiteral("未知位置"))
        return source;
    return source + QLatin1Char(':') + QString::number(line > 0 ? line : 0)
           + QLatin1Char(' ') + normalizedFunction(function);
}

QString formatRecord(const Record &record)
{
    const QDateTime timestamp = record.timestamp.isValid()
                                    ? record.timestamp
                                    : QDateTime::currentDateTime();
    const QString module = moduleName(record.category);
    const QString thread = record.thread.isEmpty() ? QStringLiteral("工作线程") : record.thread;
    const QString source = sourceLocation(record.file, record.line, record.function);
    const QString message = normalizedMessage(record.message);

    QString line = timestamp.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
    line += QStringLiteral(" [") + levelName(record.level) + QStringLiteral("] [")
            + thread + QStringLiteral("] [") + module + QStringLiteral("] [")
            + source + QStringLiteral("] ") + message;
    return line;
}

bool enabled(Level level, const QLoggingCategory &category)
{
    if (static_cast<int>(level) < g_minimumLevel.load(std::memory_order_relaxed))
        return false;
    switch (level) {
    case Level::Debug:
        return category.isDebugEnabled();
    case Level::Info:
        return category.isInfoEnabled();
    case Level::Warning:
        return category.isWarningEnabled();
    case Level::Error:
        return category.isCriticalEnabled();
    case Level::Fatal:
        return true;
    }
    return false;
}

void install()
{
    if (g_installed)
        return;
    qInstallMessageHandler(messageHandler);
    g_installed = true;

    const QString value = configuredLevelText();
    if (value.isEmpty())
        return;

    Level level = Level::Info;
    if (parseLevel(value, &level)) {
        setMinimumLevel(level);
    } else {
        writeInternal(Level::Warning,
                      QStringLiteral("日志级别参数无效，已回退为信息：%1").arg(value),
                      __FILE__, __LINE__, Q_FUNC_INFO);
    }
}

bool attachFile(const QString &preferredDir, const QString &fallbackDir)
{
    {
        QMutexLocker locker(&g_mutex);
        if (g_logFile != nullptr && g_logFile->isOpen())
            return true;
    }

    QStringList directories;
    directories.append(preferredDir);
    if (!fallbackDir.isEmpty()
        && QFileInfo(fallbackDir).absoluteFilePath()
               != QFileInfo(preferredDir).absoluteFilePath())
        directories.append(fallbackDir);

    for (const QString &directory : std::as_const(directories)) {
        if (directory.isEmpty())
            continue;
        if (!QDir(directory).exists() && !QDir().mkpath(directory))
            continue;

        const QString path = uniqueSessionPath(directory);
        QFile *file = new QFile(path);
        if (!file->open(QIODevice::WriteOnly | QIODevice::Text)) {
            const QString error = file->errorString();
            delete file;
            writeInternal(Level::Error,
                          QStringLiteral("日志文件打开失败：%1，原因=%2")
                              .arg(path, error),
                          __FILE__, __LINE__, Q_FUNC_INFO);
            continue;
        }

        {
            QMutexLocker locker(&g_mutex);
            g_logFile = file;
            g_logPath = QFileInfo(path).absoluteFilePath();
            g_unflushedBytes = 0;
            g_lastFlush.start();
        }

        const int removed = pruneOldLogs(directory, kKeepLogFiles, path);
        if (removed >= 0) {
            MVP_LOG_INFO(lcApp) << "日志目录清理完成，最多保留 10 个，本次删除"
                                << removed << "个";
        } else {
            MVP_LOG_WARNING(lcApp) << "日志目录清理失败，目录=" << directory;
        }
        return true;
    }

    writeInternal(Level::Error,
                  QStringLiteral("日志目录不可写，日志只输出到 stderr；已尝试：%1")
                      .arg(directories.join(QStringLiteral("；"))),
                  __FILE__, __LINE__, Q_FUNC_INFO);
    return false;
}

QString currentLogPath()
{
    QMutexLocker locker(&g_mutex);
    return g_logPath;
}

void flush()
{
    QMutexLocker locker(&g_mutex);
    if (g_logFile != nullptr && g_logFile->isOpen()) {
        g_logFile->flush();
        g_unflushedBytes = 0;
        g_lastFlush.restart();
    }
}

void setMinimumLevel(Level level)
{
    g_minimumLevel.store(static_cast<int>(level), std::memory_order_relaxed);
}

Level minimumLevel()
{
    return static_cast<Level>(g_minimumLevel.load(std::memory_order_relaxed));
}

QString sessionFileName(const QDateTime &timestamp, qint64 processId)
{
    return QStringLiteral("MusicVideoPlayer_%1_p%2.log")
        .arg(timestamp.toString(QStringLiteral("yyyyMMdd_HHmmss_zzz")))
        .arg(processId);
}

int pruneOldLogs(const QString &directory, int keep, const QString &currentPath)
{
    QDir dir(directory);
    if (!dir.exists())
        return -1;
    keep = qMax(1, keep);

    const QString current = QFileInfo(currentPath).absoluteFilePath();
    const QRegularExpression sessionPattern(
        QStringLiteral("^MusicVideoPlayer_(\\d{8}_\\d{6}_\\d{3})_p\\d+(?:_\\d+)?\\.log$"));
    const QStringList legacyNames = {
        QStringLiteral("MusicVideoPlayer.log"),
        QStringLiteral("MusicVideoPlayer.log.1"),
        QStringLiteral("MusicVideoPlayer.log.1.old"),
    };

    struct Candidate
    {
        QString path;
        QDateTime timestamp;
    };
    QVector<Candidate> candidates;
    const QFileInfoList entries =
        dir.entryInfoList(QStringList() << QStringLiteral("MusicVideoPlayer*.log")
                                       << QStringLiteral("MusicVideoPlayer*.log.*"),
                          QDir::Files | QDir::NoSymLinks);
    for (const QFileInfo &entry : entries) {
        const QString name = entry.fileName();
        const QRegularExpressionMatch match = sessionPattern.match(name);
        if (match.hasMatch()) {
            const QDateTime stamp =
                QDateTime::fromString(match.captured(1), QStringLiteral("yyyyMMdd_HHmmss_zzz"));
            if (!stamp.isValid())
                continue;
            candidates.append({entry.absoluteFilePath(), stamp});
        } else if (legacyNames.contains(name)) {
            // 旧轮转格式已废弃，排序时视为最旧，优先于任何会话文件清理。
            candidates.append({entry.absoluteFilePath(), QDateTime()});
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate &left, const Candidate &right) {
                  if (left.timestamp != right.timestamp)
                      return left.timestamp < right.timestamp;
                  return left.path < right.path;
              });

    int removed = 0;
    for (int i = 0; i < candidates.size() && candidates.size() - removed > keep; ++i) {
        if (candidates.at(i).path == current)
            continue;
        if (QFile::remove(candidates.at(i).path))
            ++removed;
    }
    return removed;
}

} // namespace Logging
