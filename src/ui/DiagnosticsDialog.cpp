/// @file DiagnosticsDialog.cpp
/// @brief 播放与日志诊断面板实现。
#include "ui/DiagnosticsDialog.h"

#include "cache/CacheAccess.h"
#include "cache/CacheIoService.h"
#include "core/PlaybackController.h"
#include "net/HttpClient.h"
#include "settings/AppSettings.h"
#include "settings/AppShortcuts.h"
#include "ui/ThemeManager.h"
#include "storage/StoragePaths.h"
#include "util/DiagnosticPackage.h"
#include "util/LogTail.h"
#include "util/Logging.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMediaMetaData>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSysInfo>
#include <QTextDocument>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace {

constexpr int kMaxViewLines = 4000;
constexpr qint64 kReadChunkBytes = 256 * 1024;

QString printableBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024)
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    if (bytes < 1024ll * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

QStringList crashDirectories()
{
    QStringList dirs;
    const QString appCrash = QDir(QCoreApplication::applicationDirPath())
                                 .filePath(QStringLiteral("log/crash"));
    if (QFileInfo(appCrash).isDir())
        dirs.append(appCrash);

    const QString localAppData = qEnvironmentVariable("LOCALAPPDATA");
    if (!localAppData.isEmpty()) {
        const QString userCrash = QDir(localAppData)
                                      .filePath(QStringLiteral("MusicVideoPlayer/crash"));
        if (QFileInfo(userCrash).isDir())
            dirs.append(userCrash);
    }
    return dirs;
}

QString mediaTypeName(MediaType type)
{
    return type == MediaType::Video ? QStringLiteral("video") : QStringLiteral("music");
}

} // namespace

DiagnosticsDialog::DiagnosticsDialog(PlaybackController *player, QWidget *parent)
    : QDialog(parent)
    , m_player(player)
{
    buildUi();
    // 独立非模态窗口不继承主窗口标题栏配色；显式应用主题，
    // 避免深色日志面板上方残留系统白底黑字标题栏。
    ThemeManager::instance().applyWindowChrome(this);
    reloadLog();

    m_timer = new QTimer(this);
    m_timer->setInterval(600);
    connect(m_timer, &QTimer::timeout, this, &DiagnosticsDialog::followLog);
    m_timer->start();

    // 缓存树统计在后台线程完成后回本对象；连接带 this 作上下文，
    // 面板关闭时自动断开，迟到的统计不会再写文件。
    connect(CacheIoService::instance(), &CacheIoService::treeStatsReady, this,
            &DiagnosticsDialog::onTreeStatsReady);
}

void DiagnosticsDialog::buildUi()
{
    // 独立非模态窗口必须有自己的对象名，主题 QSS 才能命中；
    // 否则全局浅色文字落在系统白底上，日志面板几乎不可读。
    setObjectName(QStringLiteral("DiagnosticsDialog"));
    setWindowTitle(tr("诊断与日志"));
    setMinimumSize(760, 520);
    resize(980, 680);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 16, 16, 16);
    root->setSpacing(10);

    auto *header = new QHBoxLayout;
    auto *title = new QLabel(tr("播放与日志诊断"), this);
    QFont titleFont = title->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 2);
    title->setFont(titleFont);
    header->addWidget(title);
    header->addStretch(1);

    auto *openDir = new QPushButton(tr("打开日志目录"), this);
    auto *exportButton = new QPushButton(tr("导出诊断包"), this);
    auto *closeButton = new QPushButton(tr("关闭"), this);
    header->addWidget(openDir);
    header->addWidget(exportButton);
    header->addWidget(closeButton);
    root->addLayout(header);

    m_logChoice = new QComboBox(this);
    // 日志名较长，用最小内容长度保证下拉框能完整显示“当前”标记而不是省略号。
    m_logChoice->setMinimumContentsLength(44);
    m_logChoice->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto *logRow = new QHBoxLayout;
    logRow->setSpacing(8);
    logRow->addWidget(new QLabel(tr("日志文件"), this));
    logRow->addWidget(m_logChoice, 1);
    root->addLayout(logRow);

    m_path = new QLabel(this);
    m_path->setWordWrap(true);
    m_path->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_path->setText(tr("正在读取日志路径…"));
    root->addWidget(m_path);

    auto *filters = new QHBoxLayout;
    filters->setSpacing(8);
    filters->addWidget(new QLabel(tr("级别"), this));
    m_level = new QComboBox(this);
    m_level->addItem(tr("全部级别"), QString());
    for (const QString &level : {QStringLiteral("调试"), QStringLiteral("信息"),
                                 QStringLiteral("警告"), QStringLiteral("错误"),
                                 QStringLiteral("致命")}) {
        m_level->addItem(level, level);
    }
    filters->addWidget(m_level);

    filters->addWidget(new QLabel(tr("模块"), this));
    m_module = new QComboBox(this);
    m_module->addItem(tr("全部模块"), QString());
    filters->addWidget(m_module);

    m_keyword = new QLineEdit(this);
    m_keyword->setPlaceholderText(tr("按关键词过滤（不区分大小写）"));
    m_keyword->setClearButtonEnabled(true);
    filters->addWidget(m_keyword, 1);

    m_follow = new QCheckBox(tr("自动跟随"), this);
    m_follow->setChecked(true);
    filters->addWidget(m_follow);
    root->addLayout(filters);

    m_view = new QPlainTextEdit(this);
    m_view->setReadOnly(true);
    m_view->setUndoRedoEnabled(false);
    m_view->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_view->setMaximumBlockCount(kMaxViewLines);
    m_view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_view->setPlaceholderText(tr("当前日志还没有内容"));
    root->addWidget(m_view, 1);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    root->addWidget(m_status);

    connect(m_logChoice, &QComboBox::currentIndexChanged, this, [this] {
        const QString path = m_logChoice->currentData().toString();
        if (path.isEmpty())
            return;
        const bool live = !m_liveLogPath.isEmpty()
                          && QFileInfo(path).absoluteFilePath()
                                 == QFileInfo(m_liveLogPath).absoluteFilePath();
        loadLog(path, live);
    });
    connect(m_level, &QComboBox::currentIndexChanged, this,
            [this] { rebuildView(); });
    connect(m_module, &QComboBox::currentIndexChanged, this,
            [this] { rebuildView(); });
    connect(m_keyword, &QLineEdit::textChanged, this, [this] { rebuildView(); });
    connect(m_follow, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked)
            followLog();
    });
    connect(openDir, &QPushButton::clicked, this, &DiagnosticsDialog::openLogDirectory);
    connect(exportButton, &QPushButton::clicked, this, &DiagnosticsDialog::exportPackage);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);
}

void DiagnosticsDialog::reloadLog()
{
    m_liveLogPath = Logging::currentLogPath();
    populateLogChoices();
    loadLog(m_liveLogPath, true);
}

void DiagnosticsDialog::populateLogChoices()
{
    const QSignalBlocker blocker(m_logChoice);
    m_logChoice->clear();

    QStringList paths;
    if (!m_liveLogPath.isEmpty())
        paths.append(QFileInfo(m_liveLogPath).absoluteFilePath());

    // 与日志保留策略使用同一目录和文件名范围，只列出本项目的会话日志。
    if (!m_liveLogPath.isEmpty()) {
        const QDir dir = QFileInfo(m_liveLogPath).absoluteDir();
        const QFileInfoList entries = dir.entryInfoList(
            QStringList() << QStringLiteral("MusicVideoPlayer*.log")
                          << QStringLiteral("MusicVideoPlayer*.log.*"),
            QDir::Files | QDir::NoSymLinks, QDir::Time);
        for (const QFileInfo &entry : entries) {
            const QString path = entry.absoluteFilePath();
            if (!paths.contains(path))
                paths.append(path);
        }
    }

    const QString livePath = QFileInfo(m_liveLogPath).absoluteFilePath();
    for (const QString &path : paths) {
        const QFileInfo info(path);
        QString text = info.fileName();
        if (!livePath.isEmpty() && info.absoluteFilePath() == livePath)
            text += tr("（当前）");
        m_logChoice->addItem(text, info.absoluteFilePath());
        m_logChoice->setItemData(m_logChoice->count() - 1, info.absoluteFilePath(),
                                 Qt::ToolTipRole);
    }
    if (m_logChoice->count() > 0)
        m_logChoice->setCurrentIndex(0);
}

void DiagnosticsDialog::loadLog(const QString &path, bool liveLog)
{
    m_logPath = path;
    m_liveSelected = liveLog;
    m_offset = 0;
    m_lines.clear();

    m_follow->setEnabled(liveLog);
    m_follow->setToolTip(liveLog ? QString()
                                 : tr("历史日志不会继续写入，已停止自动跟随"));
    if (!liveLog)
        m_follow->setChecked(false);

    if (m_logPath.isEmpty()) {
        m_path->setText(tr("日志文件尚未打开；当前进程可能未成功获取日志目录。"));
        rebuildView();
        updateStatus(tr("没有可读取的当前日志"));
        return;
    }

    m_path->setText(liveLog ? tr("当前日志：%1").arg(m_logPath)
                            : tr("历史日志：%1").arg(m_logPath));
    if (liveLog) {
        // 先让日志系统的缓冲落盘，否则面板可能看不到刚写下的最后几条。
        Logging::flush();
    }

    QString error;
    if (!LogTail::readTail(m_logPath, kReadChunkBytes, kMaxViewLines, &m_lines, &m_offset,
                           &error)) {
        updateStatus(error);
        return;
    }
    updateModuleChoices();
    rebuildView();
}

void DiagnosticsDialog::updateModuleChoices()
{
    QStringList modules;
    for (const QString &line : m_lines) {
        const LogTail::ParsedLine parsed = LogTail::parseLine(line);
        if (parsed.parsed && !parsed.module.isEmpty() && !modules.contains(parsed.module))
            modules.append(parsed.module);
    }
    modules.sort(Qt::CaseInsensitive);

    QStringList existing;
    for (int i = 0; i < m_module->count(); ++i) {
        const QString value = m_module->itemData(i).toString();
        if (!value.isEmpty())
            existing.append(value);
    }
    if (modules == existing)
        return;

    const QString selected = m_module->currentData().toString();
    const QSignalBlocker blocker(m_module);
    m_module->clear();
    m_module->addItem(tr("全部模块"), QString());
    for (const QString &module : modules)
        m_module->addItem(module, module);
    if (!selected.isEmpty()) {
        const int index = m_module->findData(selected);
        if (index >= 0)
            m_module->setCurrentIndex(index);
    }
}

void DiagnosticsDialog::rebuildView()
{
    LogTail::Filter filter;
    filter.level = m_level->currentData().toString();
    filter.module = m_module->currentData().toString();
    filter.keyword = m_keyword->text();

    QStringList visible;
    visible.reserve(m_lines.size());
    for (const QString &line : m_lines) {
        if (LogTail::matches(line, filter))
            visible.append(line);
    }
    m_view->setPlainText(visible.join(QLatin1Char('\n')));
    if (m_follow->isChecked())
        m_view->verticalScrollBar()->setValue(m_view->verticalScrollBar()->maximum());
    updateStatus();
}

void DiagnosticsDialog::followLog()
{
    if (!m_liveSelected || !m_follow->isChecked() || m_logPath.isEmpty())
        return;

    QStringList newLines;
    QString error;
    if (!LogTail::readChunk(m_logPath, &m_offset, kReadChunkBytes, &newLines, &error)) {
        updateStatus(error);
        return;
    }
    if (newLines.isEmpty())
        return;

    const bool wasAtBottom =
        m_view->verticalScrollBar()->value() >= m_view->verticalScrollBar()->maximum() - 2;
    m_lines.append(newLines);
    bool trimmed = false;
    if (m_lines.size() > kMaxViewLines) {
        m_lines = m_lines.mid(m_lines.size() - kMaxViewLines);
        trimmed = true;
    }

    updateModuleChoices();
    if (trimmed) {
        // 原始行被截断后，视图也必须按同一窗口重建，否则会把旧行留在上方。
        rebuildView();
    } else {
        LogTail::Filter filter;
        filter.level = m_level->currentData().toString();
        filter.module = m_module->currentData().toString();
        filter.keyword = m_keyword->text();
        for (const QString &line : newLines) {
            if (LogTail::matches(line, filter))
                m_view->appendPlainText(line);
        }
        if (wasAtBottom)
            m_view->verticalScrollBar()->setValue(m_view->verticalScrollBar()->maximum());
        updateStatus();
    }
}

void DiagnosticsDialog::updateStatus(const QString &message)
{
    const qint64 size = m_logPath.isEmpty() ? 0 : QFileInfo(m_logPath).size();
    QString text = tr("显示 %1 行 · 已加载 %2 行 · 日志 %3")
                       .arg(m_view->document()->blockCount())
                       .arg(m_lines.size())
                       .arg(printableBytes(size));
    if (!message.isEmpty())
        text = message + QStringLiteral(" · ") + text;
    if (!m_liveSelected)
        text += tr(" · 历史日志（不自动刷新）");
    m_status->setText(text);
}

void DiagnosticsDialog::openLogDirectory()
{
    if (m_logPath.isEmpty())
        return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(m_logPath).absolutePath()));
}

/// @brief 导出诊断包：先把缓存树统计交给后台线程，再回到界面线程压缩落盘。
/// @note 缓存根在 HLS 播放后可能有上万分片，QDirIterator 在界面线程跑会整窗
///       冻结；这里只把"统计"异步化，压缩阶段仍同步（导出本来就有等待提示）。
void DiagnosticsDialog::exportPackage()
{
    if (m_exporting)
        return;
    Logging::flush();

    const QString outputDir = StoragePaths::dataFile(QStringLiteral("diagnostics"));
    if (!QDir().mkpath(outputDir)) {
        QMessageBox::warning(this, tr("导出失败"),
                             tr("无法创建诊断包目录：%1").arg(outputDir));
        return;
    }

    m_exportTarget = QDir(outputDir).filePath(
        QStringLiteral("diagnostics-%1.zip")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))));
    m_exporting = true;
    updateStatus(tr("正在统计缓存目录并打包诊断信息…"));
    CacheIoService::instance()->scanTree(CacheAccess::rootDir());
}

/// @brief 缓存树统计完成：补齐快照并执行真正的打包。
void DiagnosticsDialog::onTreeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                                         int partialMarkers, int resumeMarkers)
{
    // 用户可能在统计期间关掉面板；此时不再继续写文件。
    if (!m_exporting || m_exportTarget.isEmpty())
        return;

    QJsonObject cacheStats;
    cacheStats.insert(QStringLiteral("totalBytes"), static_cast<double>(totalBytes));
    cacheStats.insert(QStringLiteral("files"), files);
    cacheStats.insert(QStringLiteral("completeMarkers"), completeMarkers);
    cacheStats.insert(QStringLiteral("partialMarkers"), partialMarkers);
    cacheStats.insert(QStringLiteral("resumeMarkers"), resumeMarkers);

    const QString target = m_exportTarget;
    m_exporting = false;
    m_exportTarget.clear();

    QString error;
    if (!exportDiagnosticPackage(target, m_logPath.isEmpty()
                                                ? QString()
                                                : QFileInfo(m_logPath).absolutePath(),
                                 crashDirectories(), buildSummary(), buildSettingsSnapshot(),
                                 buildPlaybackSnapshot(), buildCacheSnapshot(cacheStats),
                                 &error)) {
        MVP_LOG_ERROR(lcApp) << "诊断包导出失败" << error;
        updateStatus(tr("诊断包导出失败：%1").arg(error));
        QMessageBox::warning(this, tr("导出失败"), error);
        return;
    }

    MVP_LOG_INFO(lcApp) << "诊断包导出完成" << target;
    updateStatus(tr("诊断包已导出：%1").arg(target));
    QMessageBox box(QMessageBox::Information, tr("诊断包已导出"),
                    tr("已保存到：\n%1").arg(target), QMessageBox::Ok, this);
    auto *openFolder = box.addButton(tr("打开所在文件夹"), QMessageBox::ActionRole);
    box.exec();
    if (box.clickedButton() == openFolder)
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(target).absolutePath()));
}

QJsonObject DiagnosticsDialog::buildSummary() const
{
    QJsonObject object;
    object.insert(QStringLiteral("generatedAt"),
                  QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    object.insert(QStringLiteral("version"), QCoreApplication::applicationVersion());
    object.insert(QStringLiteral("applicationPath"), QCoreApplication::applicationDirPath());
    object.insert(QStringLiteral("processId"),
                  static_cast<double>(QCoreApplication::applicationPid()));
    object.insert(QStringLiteral("os"), QSysInfo::prettyProductName());
    object.insert(QStringLiteral("kernel"), QSysInfo::kernelType());
    object.insert(QStringLiteral("kernelVersion"), QSysInfo::kernelVersion());
    object.insert(QStringLiteral("architecture"), QSysInfo::currentCpuArchitecture());
    object.insert(QStringLiteral("qtVersion"), QString::fromLatin1(qVersion()));
    object.insert(QStringLiteral("logPath"), m_logPath);
    QJsonArray crashes;
    for (const QString &dir : crashDirectories())
        crashes.append(dir);
    object.insert(QStringLiteral("crashDirectories"), crashes);
    return object;
}

QJsonObject DiagnosticsDialog::buildSettingsSnapshot() const
{
    // 只保留可解释的行为开关；播放列表、搜索历史、脚本命令/参数和本地目录
    // 不进入诊断包，避免把用户内容或路径带出去。
    QJsonObject object;
    object.insert(QStringLiteral("theme"), AppSettings::themeId());
    object.insert(QStringLiteral("fontSizePx"), AppSettings::uiFontSizePx());
    object.insert(QStringLiteral("windowPreset"), AppSettings::windowPresetId());
    object.insert(QStringLiteral("sidebarAutoHide"), AppSettings::sidebarAutoHide());
    object.insert(QStringLiteral("sidebarWidth"), AppSettings::sidebarWidth());
    object.insert(QStringLiteral("controlsAutoHide"), AppSettings::controlsAutoHide());
    object.insert(QStringLiteral("playbackVolume"), AppSettings::playbackVolume());
    object.insert(QStringLiteral("playbackMode"), AppSettings::playbackMode());
    object.insert(QStringLiteral("preventDisplaySleep"),
                  AppSettings::preventDisplaySleepDuringVideo());
    object.insert(QStringLiteral("searchLimit"), AppSettings::searchLimit());
    object.insert(QStringLiteral("downloadConcurrency"), AppSettings::downloadConcurrency());
    object.insert(QStringLiteral("downloadLimitMb"), AppSettings::downloadLimitMb());
    object.insert(QStringLiteral("removePlaybackCacheAfterDownload"),
                  AppSettings::removePlaybackCacheAfterDownload());
    object.insert(QStringLiteral("sourceParserConfigured"),
                  !AppSettings::sourceParserCommand().trimmed().isEmpty());
    object.insert(QStringLiteral("sourceParserTimeoutMs"), AppSettings::sourceParserTimeoutMs());
    object.insert(QStringLiteral("updateAutoCheck"), AppSettings::updateAutoCheck());
    object.insert(QStringLiteral("updateChannel"), AppSettings::updateChannel());

    int boundShortcuts = 0;
    for (const AppShortcuts::Action &action : AppShortcuts::actions()) {
        if (!AppSettings::shortcut(action.id).trimmed().isEmpty())
            ++boundShortcuts;
    }
    object.insert(QStringLiteral("boundShortcuts"), boundShortcuts);
    object.insert(QStringLiteral("totalShortcuts"),
                  static_cast<int>(AppShortcuts::actions().size()));
    return object;
}

QJsonObject DiagnosticsDialog::buildPlaybackSnapshot() const
{
    QJsonObject object;
    object.insert(QStringLiteral("hasCurrentItem"),
                  m_player != nullptr && m_player->hasCurrentItem());
    if (m_player == nullptr || !m_player->hasCurrentItem())
        return object;

    const MediaItem item = m_player->currentItem();
    object.insert(QStringLiteral("title"), item.displayName());
    object.insert(QStringLiteral("type"), mediaTypeName(item.type));
    object.insert(QStringLiteral("online"), item.online);
    object.insert(QStringLiteral("quality"), item.quality);
    object.insert(QStringLiteral("durationMs"), static_cast<double>(m_player->duration()));
    object.insert(QStringLiteral("positionMs"), static_cast<double>(m_player->position()));
    object.insert(QStringLiteral("playbackRate"), m_player->playbackRate());
    object.insert(QStringLiteral("volumePercent"), m_player->volumePercent());
    object.insert(QStringLiteral("activeUpstreamUrl"),
                  HttpClient::redactUrl(m_player->activeUpstreamUrl()));
    object.insert(QStringLiteral("lastHlsVideoUrl"),
                  HttpClient::redactUrl(m_player->lastHlsVideoPlaylistUrl()));
    object.insert(QStringLiteral("lastHlsAudioUrl"),
                  HttpClient::redactUrl(m_player->lastHlsAudioPlaylistUrl()));

    if (m_player->mediaPlayer() != nullptr) {
        object.insert(QStringLiteral("playbackState"),
                      static_cast<int>(m_player->mediaPlayer()->playbackState()));
        object.insert(QStringLiteral("mediaStatus"),
                      static_cast<int>(m_player->mediaPlayer()->mediaStatus()));
        object.insert(QStringLiteral("error"),
                      m_player->mediaPlayer()->errorString());
        const QMediaMetaData metadata = m_player->mediaPlayer()->metaData();
        const QSize resolution = metadata.value(QMediaMetaData::Resolution).toSize();
        if (resolution.isValid())
            object.insert(QStringLiteral("resolution"),
                          QStringLiteral("%1×%2").arg(resolution.width()).arg(resolution.height()));
        const double frameRate = metadata.value(QMediaMetaData::VideoFrameRate).toDouble();
        if (frameRate > 0)
            object.insert(QStringLiteral("frameRate"), frameRate);
        const int videoBitRate = metadata.value(QMediaMetaData::VideoBitRate).toInt();
        if (videoBitRate > 0)
            object.insert(QStringLiteral("videoBitRate"), videoBitRate);
        const int audioBitRate = metadata.value(QMediaMetaData::AudioBitRate).toInt();
        if (audioBitRate > 0)
            object.insert(QStringLiteral("audioBitRate"), audioBitRate);
        const QString videoCodec = metadata.stringValue(QMediaMetaData::VideoCodec);
        if (!videoCodec.isEmpty())
            object.insert(QStringLiteral("videoCodec"), videoCodec);
        const QString audioCodec = metadata.stringValue(QMediaMetaData::AudioCodec);
        if (!audioCodec.isEmpty())
            object.insert(QStringLiteral("audioCodec"), audioCodec);
    }
    return object;
}

/// @brief 组装缓存快照：目录树统计来自后台线程，这里只补根目录级信息。
/// @param treeStats 由 CacheIoService 计算的总字节/文件数与各类标记数量。
QJsonObject DiagnosticsDialog::buildCacheSnapshot(const QJsonObject &treeStats) const
{
    QJsonObject object;
    const QString root = CacheAccess::rootDir();
    object.insert(QStringLiteral("root"), root);
    QDir directory(root);
    object.insert(QStringLiteral("exists"), directory.exists());
    object.insert(QStringLiteral("topLevelEntries"),
                  static_cast<int>(directory.entryList(QDir::AllEntries | QDir::NoDotAndDotDot).size()));
    for (const QString &key : {QStringLiteral("files"), QStringLiteral("totalBytes"),
                               QStringLiteral("completeMarkers"),
                               QStringLiteral("partialMarkers"),
                               QStringLiteral("resumeMarkers")}) {
        object.insert(key, treeStats.value(key));
    }
    return object;
}
