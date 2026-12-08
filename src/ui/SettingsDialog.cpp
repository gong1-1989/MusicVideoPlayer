/// @file SettingsDialog.cpp
/// @brief 系统设置页的控件绑定、草稿提交与保存流程实现。
#include "ui/SettingsDialog.h"
#include "util/Logging.h"

#include "download/DownloadConcurrency.h"
#include "net/SourceRegistry.h"
#include "settings/AppSettings.h"
#include "settings/AppShortcuts.h"
#include "settings/WindowPreset.h"
#include "ui/ShortcutSettingsWidget.h"
#include "ui/SourceManagerDialog.h"
#include "ui/ThemeManager.h"
#include "ui/UpdateSettingsWidget.h"
#include "update/UpdateSession.h"
#include "ui_SettingsDialog.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QLayoutItem>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QStyle>
#include <QUrl>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcSettings, "mvp.settings")

/// @brief 构造设置页：按页建立选项卡、按屏幕尺寸设限、绑定并载入当前值。
/// @param registry 源注册表，可为空；为空时源管理入口禁用。
/// @param http 共享 HTTP 客户端，源管理窗口试搜用。
/// @param parent 父窗口。
SettingsDialog::SettingsDialog(SourceRegistry *registry, HttpClient *http, QWidget *parent,
                               UpdateSession *updateSession)
    : QDialog(parent)
    , ui(new Ui::SettingsDialog)
    , m_registry(registry)
    , m_http(http)
    , m_updateSession(updateSession)
{
    ui->setupUi(this);
    // 卡片放在选项卡的滚动容器里时，半透明背景需要显式开启 styled background 才会绘制
    QFrame *cards[] = {ui->card_appearance, ui->card_layout, ui->card_window,
                       ui->card_behavior, ui->card_searchSettings, ui->card_shortcuts,
                       ui->card_sources, ui->card_about, ui->card_licenses};
    for (QFrame *card : cards) {
        card->setAttribute(Qt::WA_StyledBackground, true);
        // setWidget 会在 retranslateUi 之前先 polish 子控件，此时对象名还是旧值。
        // 重新 polish 一次，让 QFrame#settingsCard 的全局样式真正命中。
        card->style()->unpolish(card);
        card->style()->polish(card);
        card->update();
    }

    // QScrollArea 的 viewport 默认用调色板 Base（深色主题下是白底），
    // QSS 只把 QScrollArea 本身设成透明并不能覆盖 viewport。卡片下方
    // 会因此露出一整块白底，和深色梦幻主题完全断裂；这里显式关掉
    // viewport 的自动填充并让内容层透明，露出对话框自己的渐变背景。
    QScrollArea *pages[] = {ui->page_basic, ui->page_shortcuts, ui->page_playback,
                            ui->page_sources, ui->page_system_info};
    for (QScrollArea *page : pages) {
        if (page->viewport() != nullptr) {
            page->viewport()->setAutoFillBackground(false);
            page->viewport()->setStyleSheet(QStringLiteral("background: transparent;"));
        }
        if (page->widget() != nullptr)
            page->widget()->setAutoFillBackground(false);
    }
    ui->tabs_settings->setAutoFillBackground(false);

    // 更新页原先是 .ui 里的占位标签和禁用按钮；这里替换成独立的更新控件，
    // 避免把检查状态、镜像列表和后续下载进度塞进 SettingsDialog 的槽函数里。
    // 正常运行时会话由主窗口持有，关掉设置页下载继续进行。
    if (m_updateSession == nullptr) {
        m_ownedUpdateSession = new UpdateSession(m_http, this);
        m_updateSession = m_ownedUpdateSession;
    }
    // 先挂到页面下，避免布局类型异常时控件没有父对象而泄漏；
    // setWidget() 成功后会把它重设父对象到滚动区 viewport。
    m_updateWidget = new UpdateSettingsWidget(m_updateSession, ui->page_update);
    if (QVBoxLayout *updateLayout = qobject_cast<QVBoxLayout *>(ui->page_update->layout())) {
        while (QLayoutItem *item = updateLayout->takeAt(0)) {
            if (QWidget *widget = item->widget()) {
                // 先隐藏再延迟删除：deleteLater 要等事件循环，期间旧占位控件
                // 仍可能盖在新滚动页上。
                widget->hide();
                widget->deleteLater();
            }
            delete item;
        }
        auto *updateScroll = new QScrollArea(ui->page_update);
        updateScroll->setFrameShape(QFrame::NoFrame);
        updateScroll->setWidgetResizable(true);
        updateScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        updateScroll->setWidget(m_updateWidget);
        if (updateScroll->viewport() != nullptr) {
            updateScroll->viewport()->setAutoFillBackground(false);
            updateScroll->viewport()->setStyleSheet(QStringLiteral("background: transparent;"));
        }
        updateLayout->addWidget(updateScroll);
    }

    setWindowTitle(tr("系统设置"));
    setModal(true);

    // 快捷键不再弹独立对话框：把编辑控件直接嵌入“快捷键设置”页。
    // 控件只维护草稿，主设置页点保存时才统一校验和落盘。
    m_shortcutWidget = new ShortcutSettingsWidget(AppShortcuts::currentBindings(), this);
    ui->layout_shortcutsHost->addWidget(m_shortcutWidget);
    // 版本号以 main.cpp 的 setApplicationVersion 为准，避免关于卡和构建配置各写一份。
    if (!QCoreApplication::applicationVersion().isEmpty())
        ui->label_aboutVersion->setText(QCoreApplication::applicationVersion());

    const QRect available = screen() != nullptr ? screen()->availableGeometry()
                                                : QRect(0, 0, 1280, 800);
    // 720 是舒适宽度，不是硬下限；窄屏上必须让窗口还能完整落在屏幕内。
    setMinimumWidth(qMin(720, qMax(320, available.width() - 20)));
    // 选项卡占满根布局的剩余高度，底部按钮保持固定可见。
    ui->layout_root->setStretch(1, 1);
    setMaximumSize(available.width(), available.height() - 20);
    resize(qMin(820, available.width() - 40), qMin(620, available.height() - 60));
    ui->tabs_settings->setCurrentIndex(0);

    createWindowsIntegrationCard();
    bindUi();
    loadValues();
    // 解析器配置也属于设置页草稿：源管理只回传，点本页“保存”才写盘。
    m_stagedParserSettings.command = AppSettings::sourceParserCommand();
    m_stagedParserSettings.arguments = AppSettings::sourceParserArguments();
    m_stagedParserSettings.timeoutMs = AppSettings::sourceParserTimeoutMs();

    // 模态窗口的原生标题栏同样要跟着主题
    ThemeManager::instance().applyWindowChrome(this);
}

/// @brief 销毁 UI；子窗口由 Qt 父子关系回收。
SettingsDialog::~SettingsDialog()
{
    delete ui;
}

/// @brief 在基本设置页末尾追加 Windows 集成开关。
/// @note 四个能力都可选：文件关联只写“打开方式”，媒体键失败会跳过，
///       任务栏按钮与最近文件默认开启但不写注册表。
void SettingsDialog::createWindowsIntegrationCard()
{
    QWidget *content = ui->page_basic->widget();
    if (content == nullptr)
        return;

    auto *card = new QFrame(content);
    card->setObjectName(QStringLiteral("settingsCard"));
    card->setFrameShape(QFrame::NoFrame);
    card->setAttribute(Qt::WA_StyledBackground, true);
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(18, 14, 18, 16);
    cardLayout->setSpacing(10);

    auto *title = new QLabel(tr("Windows 集成"), card);
    title->setObjectName(QStringLiteral("label_sectionTitle"));
    cardLayout->addWidget(title);

    auto *hint = new QLabel(
        tr("只影响当前 Windows 用户。文件关联仅加入“打开方式”，不会抢占系统默认播放器；"
           "关闭后只撤销本应用写入的注册项。"),
        card);
    hint->setWordWrap(true);
    cardLayout->addWidget(hint);

    m_windowsFileAssociations =
        new QCheckBox(tr("在“打开方式”中显示本应用"), card);
    m_windowsFileAssociations->setToolTip(
        tr("支持常见音视频后缀；右键文件选择“打开方式”时可见，不会自动成为默认播放器。"));
    cardLayout->addWidget(m_windowsFileAssociations);

    m_windowsMediaKeys = new QCheckBox(tr("响应键盘全局媒体键"), card);
    m_windowsMediaKeys->setToolTip(
        tr("播放/暂停、上一首、下一首、停止；窗口不在前台也生效。被其他播放器占用时跳过注册。"));
    cardLayout->addWidget(m_windowsMediaKeys);

    m_windowsTaskbarButtons = new QCheckBox(tr("任务栏缩略图显示播放控制"), card);
    m_windowsTaskbarButtons->setToolTip(
        tr("鼠标悬停任务栏图标时显示上一首、播放/暂停、下一首。"));
    cardLayout->addWidget(m_windowsTaskbarButtons);

    m_windowsJumpList = new QCheckBox(tr("在任务栏“最近”中记录打开的文件"), card);
    m_windowsJumpList->setToolTip(
        tr("把本地打开的媒体文件写入系统最近使用，可在任务栏图标右键菜单中快速重开。"));
    cardLayout->addWidget(m_windowsJumpList);

    // 插到“关于”卡之前，避免系统信息被新卡片推到页面最底部。
    const int aboutIndex = ui->layout_basic->indexOf(ui->card_about);
    ui->layout_basic->insertWidget(aboutIndex >= 0 ? aboutIndex : ui->layout_basic->count(),
                                   card);

    // 新卡片不在 .ui 的批量 styling 列表里，需单独 polish 一次。
    card->style()->unpolish(card);
    card->style()->polish(card);
}

/// @brief 绑定所有设置控件与按钮信号。
void SettingsDialog::bindUi()
{
    m_theme = ui->combo_theme;
    m_stageTheme = ui->combo_stageTheme;
    m_fontSize = ui->combo_fontSize;
    m_windowSize = ui->combo_windowSize;
    m_searchLimit = ui->combo_searchLimit;
    m_downloadLimit = ui->combo_downloadLimit;
    m_downloadSpeedLimit = ui->combo_downloadSpeedLimit;
    m_concurrentDownloads = ui->combo_concurrentDownloads;
    m_downloadDir = ui->edit_downloadDir;
    m_browseDownloadDir = ui->btn_browseDownloadDir;
    m_removePlaybackCache = ui->checkbox_removePlaybackCache;
    m_sidebarAutoHide = ui->checkbox_sidebar;
    m_controlsAutoHide = ui->checkbox_controls;
    m_preventDisplaySleep = ui->checkbox_preventDisplaySleep;
    m_sourcesLabel = ui->label_sources;
    m_sourcesButton = ui->btn_sources;

    // ---------------------------------------------------------- 外观
    // 每次打开设置页都重扫 resources/themes：用户新放的主题无需重启即可选择。
    ThemeManager::instance().refreshUserThemes();
    for (const ThemeInfo &theme : ThemeManager::instance().themes())
        m_theme->addItem(theme.name, theme.id);

    for (int pixels : {10, 11, 12, 13, 14, 15, 16, 18, 20})
        m_fontSize->addItem(tr("%1 px").arg(pixels), pixels);
    m_fontSize->setToolTip(
        tr("真实像素字号，默认 13 px；列表、设置页和音乐动感视图都会一起调整。"));

    // 舞台主题：只换动感视图的配色表，不改构图；表项顺序就是色表序号。
    m_stageTheme->clear();
    const QStringList stageNames = AppSettings::visualThemeNames();
    for (int i = 0; i < stageNames.size(); ++i)
        m_stageTheme->addItem(stageNames.at(i), i);
    m_stageTheme->setToolTip(
        tr("音乐动感视图的配色（光晕核心那套舞台），与界面主题互不影响。"));

    // ---------------------------------------------------------- 窗口
    int presetCount = 0;
    const WindowPresetEntry *presets = windowPresetTable(&presetCount);
    for (int i = 0; i < presetCount; ++i) {
        const WindowPresetEntry &entry = presets[i];
        QString label;
        switch (entry.preset) {
        case WindowPreset::Auto:
            label = tr("自适应屏幕（推荐）");
            break;
        case WindowPreset::P720:
            label = tr("%1 × %2（720p）").arg(entry.size.width()).arg(entry.size.height());
            break;
        case WindowPreset::P768:
            label = tr("%1 × %2（笔记本常见）").arg(entry.size.width()).arg(entry.size.height());
            break;
        case WindowPreset::P1080:
            label = tr("%1 × %2（1080p）").arg(entry.size.width()).arg(entry.size.height());
            break;
        case WindowPreset::Last:
            label = tr("记住上次关闭时的大小");
            break;
        default:
            label = tr("%1 × %2").arg(entry.size.width()).arg(entry.size.height());
            break;
        }
        m_windowSize->addItem(label, QString::fromLatin1(entry.id));
    }

    // ---------------------------------------------------------- 播放与搜索
    for (int limit : {10, 20, 30, 50})
        m_searchLimit->addItem(tr("%1 条").arg(limit), limit);
    m_searchLimit->setToolTip(
        tr("所有搜索源都按这里的条数抓取；条数越大，单源耗时越长。界面提供 10/20/30/50 条，"
           "配置文件里的其它值会作为“当前配置”保留。"));

    for (int limitMb : {2048, 4096, 8192, 16384}) {
        const QString label = limitMb >= 1024
            ? tr("%1 GB").arg(limitMb / 1024)
            : tr("%1 MB").arg(limitMb);
        m_downloadLimit->addItem(label, limitMb);
    }
    m_downloadLimit->setToolTip(
        tr("单个文件超过该体积会停止下载并提示失败，避免异常大文件占满磁盘。"));

    m_downloadSpeedLimit->addItem(tr("不限速"), 0);
    m_downloadSpeedLimit->addItem(tr("256 KB/s"), 256);
    m_downloadSpeedLimit->addItem(tr("512 KB/s"), 512);
    m_downloadSpeedLimit->addItem(tr("1 MB/s"), 1024);
    m_downloadSpeedLimit->addItem(tr("2 MB/s"), 2048);
    m_downloadSpeedLimit->addItem(tr("5 MB/s"), 5120);
    m_downloadSpeedLimit->addItem(tr("10 MB/s"), 10240);
    m_downloadSpeedLimit->setToolTip(
        tr("所有下载任务共享这个带宽，0 表示不限速；保存后立即作用于正在运行的任务。"));

    // 智能推荐是 0；其余为固定路数。QComboBox 默认不可编辑，避免键盘输入
    // 任意数字绕过 1..10 的范围。
    m_concurrentDownloads->setEditable(false);
    m_concurrentDownloads->addItem(
        tr("智能推荐（当前 %1 路）").arg(DownloadConcurrency::recommended()),
        DownloadConcurrency::kSmart);
    for (int count = DownloadConcurrency::kMin; count <= DownloadConcurrency::kMax; ++count)
        m_concurrentDownloads->addItem(tr("%1 路").arg(count), count);
    m_concurrentDownloads->setToolTip(
        tr("智能推荐按 CPU 核数与网络类型计算；固定路数范围 1–10。"
           "HLS 单任务会额外开多路连接，过高容易触发源站限流。"));

    m_downloadDir->setToolTip(
        tr("下载任务直接保存到这个目录，不再弹路径选择；同名文件会自动加序号。"));

    connect(m_sourcesButton, &QPushButton::clicked, this,
            &SettingsDialog::openSourceManager);
    connect(ui->btn_openLicenses, &QPushButton::clicked, this,
            &SettingsDialog::openLicensesFolder);
    connect(m_browseDownloadDir, &QPushButton::clicked, this, [this] {
        const QString dir = QFileDialog::getExistingDirectory(
            this, tr("选择默认下载目录"), m_downloadDir->text());
        if (!dir.isEmpty()) {
            m_downloadDir->setText(QDir::cleanPath(dir));
            m_downloadDir->setCursorPosition(0);
            m_downloadDir->setToolTip(
                tr("当前目录：%1\n下载任务直接保存到这个目录，不再弹路径选择；同名文件会自动加序号。")
                    .arg(QDir::cleanPath(dir)));
        }
    });
    connect(ui->btn_cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(ui->btn_save, &QPushButton::clicked, this, &SettingsDialog::accept);
}

/// @brief 把当前配置载入控件。
/// @note 遇到不在预设列表里的历史值会临时追加“当前配置”项，避免保存时被静默改掉。
void SettingsDialog::loadValues()
{    const int themeIndex = m_theme->findData(AppSettings::themeId());
    if (themeIndex >= 0)
        m_theme->setCurrentIndex(themeIndex);

    const int fontSize = AppSettings::uiFontSizePx();
    int fontIndex = m_fontSize->findData(fontSize);
    if (fontIndex < 0) {
        m_fontSize->addItem(tr("%1 px（当前配置）").arg(fontSize), fontSize);
        fontIndex = m_fontSize->count() - 1;
    }
    m_fontSize->setCurrentIndex(fontIndex);

    // 舞台主题：找不到对应项时说明配置里存了越界值，回落到第 0 套。
    const int stageIndex = m_stageTheme->findData(AppSettings::visualTheme());
    m_stageTheme->setCurrentIndex(stageIndex >= 0 ? stageIndex : 0);

    const int windowIndex = m_windowSize->findData(AppSettings::windowPresetId());
    if (windowIndex >= 0)
        m_windowSize->setCurrentIndex(windowIndex);

    const int limitIndex = m_searchLimit->findData(AppSettings::searchLimit());
    if (limitIndex >= 0) {
        m_searchLimit->setCurrentIndex(limitIndex);
    } else {
        // 兼容手工改过配置或旧版本的值：不要静默落回 10 条，
        // 否则用户一保存就把真实配置改掉了。
        const int current = AppSettings::searchLimit();
        m_searchLimit->addItem(tr("%1 条（当前配置）").arg(current), current);
        m_searchLimit->setCurrentIndex(m_searchLimit->count() - 1);
    }

    const int downloadLimit = AppSettings::downloadLimitMb();
    int downloadIndex = m_downloadLimit->findData(downloadLimit);
    if (downloadIndex < 0) {
        const QString label = (downloadLimit >= 1024 && downloadLimit % 1024 == 0)
            ? tr("%1 GB（当前配置）").arg(downloadLimit / 1024)
            : tr("%1 MB（当前配置）").arg(downloadLimit);
        m_downloadLimit->addItem(label, downloadLimit);
        downloadIndex = m_downloadLimit->count() - 1;
    }
    if (downloadIndex >= 0)
        m_downloadLimit->setCurrentIndex(downloadIndex);

    const int speedKbps = AppSettings::downloadSpeedLimitKBps();
    int speedIndex = m_downloadSpeedLimit->findData(speedKbps);
    if (speedIndex < 0) {
        m_downloadSpeedLimit->addItem(tr("自定义 %1 KB/s（当前配置）").arg(speedKbps),
                                      speedKbps);
        speedIndex = m_downloadSpeedLimit->count() - 1;
    }
    if (speedIndex >= 0)
        m_downloadSpeedLimit->setCurrentIndex(speedIndex);

    const int concurrency = AppSettings::downloadConcurrency();
    const int concurrencyIndex = m_concurrentDownloads->findData(concurrency);
    if (concurrencyIndex >= 0)
        m_concurrentDownloads->setCurrentIndex(concurrencyIndex);

    m_downloadDir->setText(AppSettings::downloadDir());
    m_downloadDir->setCursorPosition(0);
    m_downloadDir->setToolTip(
        tr("当前目录：%1\n下载任务直接保存到这个目录，不再弹路径选择；同名文件会自动加序号。")
            .arg(AppSettings::downloadDir()));

    m_removePlaybackCache->setChecked(AppSettings::removePlaybackCacheAfterDownload());
    m_removePlaybackCache->setToolTip(
        tr("默认开启。删除 Data/media-cache 中该条目的播放缓存，同时删除 "
           "Data/lyrics-cache 里的对应歌词；下载文件本身不受影响。"));

    m_sidebarAutoHide->setChecked(AppSettings::sidebarAutoHide());
    m_controlsAutoHide->setChecked(AppSettings::controlsAutoHide());
    m_preventDisplaySleep->setChecked(AppSettings::preventDisplaySleepDuringVideo());

    if (m_windowsFileAssociations != nullptr)
        m_windowsFileAssociations->setChecked(AppSettings::windowsFileAssociations());
    if (m_windowsMediaKeys != nullptr)
        m_windowsMediaKeys->setChecked(AppSettings::windowsGlobalMediaKeys());
    if (m_windowsTaskbarButtons != nullptr)
        m_windowsTaskbarButtons->setChecked(AppSettings::windowsTaskbarButtons());
    if (m_windowsJumpList != nullptr)
        m_windowsJumpList->setChecked(AppSettings::windowsJumpListRecent());

    refreshSourcesLabel();
}

/// @brief 刷新“已启用 x 个源（共 y 个）”标签和悬停说明。
void SettingsDialog::refreshSourcesLabel()
{
    if (m_sourcesLabel == nullptr)
        return;
    if (m_registry == nullptr) {
        m_sourcesLabel->setText(tr("未连接源仓库"));
        m_sourcesButton->setEnabled(false);
        return;
    }

    const QVector<SourceConfig> sources =
        m_sourcesDirty ? m_stagedSources : m_registry->sources();
    int enabled = 0;
    for (const SourceConfig &config : sources) {
        if (config.enabled && config.isValid())
            ++enabled;
    }
    m_sourcesLabel->setText(tr("已启用 %1 个源（共 %2 个）").arg(enabled).arg(sources.size()));
    m_sourcesButton->setToolTip(
        tr("源管理里的“保存”只改本页草稿；点本页“保存”才写入 sources.json，点“取消”会丢弃。"));
}

/// @brief 打开源管理窗口，只接收草稿，不立即写盘。
void SettingsDialog::openSourceManager()
{
    if (m_registry == nullptr)
        return;

    // 延迟提交：源管理只返回草稿，设置页确认后才真正写盘，取消可整体回滚
    SourceManagerDialog dialog(m_registry, this, true);
    if (m_sourcesDirty)
        dialog.setDraftSources(m_stagedSources);
    dialog.setParserSettings(m_stagedParserSettings);
    if (dialog.exec() == QDialog::Accepted) {
        m_stagedSources = dialog.committedSources();
        m_sourcesDirty = true;
        if (dialog.parserSettingsDirty()) {
            m_stagedParserSettings = dialog.parserSettings();
            m_parserDirty = true;
        }
        refreshSourcesLabel();
    }
}

/// @brief 打开随发布包提供的许可证目录。
/// @note 源码构建目录通常没有 licenses/；此时给出明确路径提示，不伪造文件。
void SettingsDialog::openLicensesFolder()
{
    const QString directory =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("licenses"));
    if (!QFileInfo(directory).isDir()) {
        QMessageBox::information(
            this, tr("许可证目录不存在"),
            tr("当前程序目录没有 licenses/ 目录。\n\n发布包会在该位置随附第三方许可证文本；"
               "源码构建请从仓库 licenses/ 目录查看。\n\n预期路径：%1")
                .arg(QDir::toNativeSeparators(directory)));
        return;
    }
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory))) {
        QMessageBox::warning(this, tr("无法打开许可证目录"),
                             tr("系统没有可用的文件管理器，请手动访问：\n%1")
                                 .arg(QDir::toNativeSeparators(directory)));
    }
}

/// @brief 确认保存：先创建/校验下载目录，再提交源配置、设置与快捷键。
/// @note 下载目录是唯一可能失败的外部副作用，必须先校验，避免先写源后
///       目录失败导致无法整体回滚；源配置写失败则停留在本页。
void SettingsDialog::accept()
{
    // 快捷键是纯内存草稿，先校验重复；冲突时停在设置页并直接切到快捷键页，
    // 避免已经写了一半的源配置或下载目录留下半套状态。
    if (m_shortcutWidget != nullptr && !m_shortcutWidget->validateAndWarn(this)) {
        ui->tabs_settings->setCurrentWidget(ui->page_shortcuts);
        return;
    }

    // 先校验唯一可能失败的外部副作用（下载目录），再提交源配置和设置。
    // 目录失败时不会留下已写一半的源设置。
    QString downloadDir = m_downloadDir->text().trimmed();
    if (downloadDir.isEmpty())
        downloadDir = AppSettings::downloadDir();
    QDir dir(downloadDir);
    if (!dir.exists() && !QDir().mkpath(dir.absolutePath())) {
        QMessageBox::warning(
            this, tr("下载目录不可用"),
            tr("无法创建目录：\n%1\n\n请换一个可写目录。").arg(dir.absolutePath()));
        return;
    }

    // 目录校验通过后再提交源草稿；写盘失败就留在设置页，不能把其余设置当作已保存。
    if (m_sourcesDirty) {
        if (m_registry == nullptr || !m_registry->replaceAll(m_stagedSources)) {
            QMessageBox::warning(
                this, tr("保存失败"),
                m_registry == nullptr
                    ? tr("未连接源仓库，无法保存搜索源。")
                    : (m_registry->lastError().isEmpty()
                           ? tr("无法写入 sources.json，请检查 Data 目录权限。")
                           : m_registry->lastError()));
            return;
        }
        m_sourcesDirty = false;
    }

    // 解析器配置和源列表一样是设置页草稿，源保存成功后才一起写盘；
    // 这样在源管理里改了解析器又取消系统设置，不会留下半套配置。
    if (m_parserDirty) {
        AppSettings::setSourceParserCommand(m_stagedParserSettings.command.trimmed());
        AppSettings::setSourceParserArguments(m_stagedParserSettings.arguments.trimmed());
        AppSettings::setSourceParserTimeoutMs(m_stagedParserSettings.timeoutMs);
        m_parserDirty = false;
    }

    if (m_updateWidget != nullptr)
        m_updateWidget->save();

    AppSettings::setThemeId(m_theme->currentData().toString());
    AppSettings::setUiFontSizePx(m_fontSize->currentData().toInt());
    AppSettings::setVisualTheme(m_stageTheme->currentData().toInt());
    AppSettings::setWindowPresetId(m_windowSize->currentData().toString());
    AppSettings::setSearchLimit(m_searchLimit->currentData().toInt());
    AppSettings::setDownloadLimitMb(m_downloadLimit->currentData().toInt());
    AppSettings::setDownloadSpeedLimitKBps(m_downloadSpeedLimit->currentData().toInt());
    AppSettings::setDownloadConcurrency(m_concurrentDownloads->currentData().toInt());

    AppSettings::setDownloadDir(dir.absolutePath());
    AppSettings::setRemovePlaybackCacheAfterDownload(m_removePlaybackCache->isChecked());
    AppSettings::setSidebarAutoHide(m_sidebarAutoHide->isChecked());
    AppSettings::setControlsAutoHide(m_controlsAutoHide->isChecked());
    AppSettings::setPreventDisplaySleepDuringVideo(m_preventDisplaySleep->isChecked());
    if (m_windowsFileAssociations != nullptr)
        AppSettings::setWindowsFileAssociations(m_windowsFileAssociations->isChecked());
    if (m_windowsMediaKeys != nullptr)
        AppSettings::setWindowsGlobalMediaKeys(m_windowsMediaKeys->isChecked());
    if (m_windowsTaskbarButtons != nullptr)
        AppSettings::setWindowsTaskbarButtons(m_windowsTaskbarButtons->isChecked());
    if (m_windowsJumpList != nullptr)
        AppSettings::setWindowsJumpListRecent(m_windowsJumpList->isChecked());
    if (m_shortcutWidget != nullptr)
        AppShortcuts::storeBindings(m_shortcutWidget->bindings());

    MVP_LOG_INFO(lcSettings) << "系统设置已保存：主题" << m_theme->currentData().toString()
                       << "舞台" << m_stageTheme->currentData().toInt()
                       << "字号" << m_fontSize->currentData().toInt() << "px"
                       << "窗口" << m_windowSize->currentData().toString()
                       << "单源条数" << m_searchLimit->currentData().toInt()
                       << "下载上限" << m_downloadLimit->currentData().toInt() << "MB"
                       << "全局限速" << m_downloadSpeedLimit->currentData().toInt() << "KB/s"
                       << "同时下载" << m_concurrentDownloads->currentData().toInt()
                       << "下载后清缓存" << m_removePlaybackCache->isChecked();
    QDialog::accept();
}
