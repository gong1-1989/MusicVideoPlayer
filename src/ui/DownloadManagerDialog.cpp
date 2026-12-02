/// @file DownloadManagerDialog.cpp
/// @brief 下载管理器窗口的数据绑定、分组展示、批量操作与队列拖拽实现。
#include "ui/DownloadManagerDialog.h"
#include "ui_DownloadManagerDialog.h"

#include "download/DownloadManager.h"
#include "download/MediaRemux.h"
#include "settings/AppSettings.h"
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include <QAction>
#include <QAbstractItemView>
#include <QApplication>
#include <QCalendarWidget>
#include <QComboBox>
#include <QDateTime>
#include <QDateTimeEdit>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLoggingCategory>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPalette>
#include <QProgressBar>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QTime>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVariant>
#include <QVBoxLayout>
#include <QVector>

Q_LOGGING_CATEGORY(lcDownloadManagerDialog, "mvp.ui.download")

namespace {

/// 拖拽队列只在本窗口内部使用；不放行默认 InternalMove，避免源行被删。
const char *kJobMime = "application/x-mvp-download-jobs";
const int kGroupRole = Qt::UserRole + 1;
const QString kCompletedGroup = QStringLiteral("completed");

/// @brief 把字节数格式化为便于阅读的 KB/MB/GB。
QString humanSize(qint64 bytes)
{
    if (bytes <= 0)
        return QStringLiteral("—");
    const double mb = double(bytes) / (1024.0 * 1024.0);
    if (mb < 1.0)
        return QStringLiteral("%1 KB").arg(qMax<qint64>(1, bytes / 1024));
    if (mb < 1024.0)
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
}

/// @brief 生成“已下载 / 总大小”文本；总大小未知时只显示已下载量。
QString sizeText(const DownloadJob &job)
{
    if (job.bytesTotal > 0)
        return QStringLiteral("%1 / %2").arg(humanSize(job.bytesReceived),
                                             humanSize(job.bytesTotal));
    return humanSize(job.bytesReceived);
}

/// @brief 把字节/秒格式化为下载速度文本。
QString speedText(qint64 bytesPerSecond)
{
    if (bytesPerSecond <= 0)
        return QStringLiteral("0 B/s");
    if (bytesPerSecond < 1024)
        return QStringLiteral("%1 B/s").arg(bytesPerSecond);
    const double kb = double(bytesPerSecond) / 1024.0;
    if (kb < 1024.0)
        return QStringLiteral("%1 KB/s").arg(kb, 0, 'f', 1);
    return QStringLiteral("%1 MB/s").arg(kb / 1024.0, 0, 'f', 2);
}

/// @brief 给 QDateTimeEdit 的日历弹层写入与当前主题一致的调色板。
/// @note 日历由 QCalendarPopup 顶层窗口承载，只靠 QDialog 后代选择器命中不到；
///       这里同时对日历、日期视图及弹层宿主设置调色板和局部样式，避免系统
///       白底渗透到月视图与导航栏。
void applyScheduleCalendarTheme(QDateTimeEdit *edit)
{
    if (edit == nullptr)
        return;
    QCalendarWidget *calendar = edit->calendarWidget();
    if (calendar == nullptr)
        return;

    const bool dark = ThemeManager::instance().current().fadeColor.lightness() < 128;
    const QColor background = dark ? QColor(0x14, 0x12, 0x2e) : QColor(0xff, 0xff, 0xff);
    const QColor base = dark ? QColor(0x0d, 0x10, 0x24) : QColor(0xff, 0xff, 0xff);
    const QColor navigation = dark ? QColor(0x20, 0x27, 0x47) : QColor(0xe9, 0xe4, 0xff);
    const QColor text = dark ? QColor(0xdf, 0xe4, 0xff) : QColor(0x2b, 0x2b, 0x45);
    const QColor selected = dark ? QColor(0x4b, 0x3f, 0xbf) : QColor(0xe6, 0xe0, 0xff);
    const QColor selectedText = dark ? QColor(Qt::white) : text;
    const QColor muted = dark ? QColor(0xcd, 0xd7, 0xff, 115) : QColor(0x46, 0x4b, 0x6e, 115);

    QPalette palette = calendar->palette();
    palette.setColor(QPalette::Window, background);
    palette.setColor(QPalette::Base, base);
    palette.setColor(QPalette::AlternateBase, background);
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Button, navigation);
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::Highlight, selected);
    palette.setColor(QPalette::HighlightedText, selectedText);
    palette.setColor(QPalette::Disabled, QPalette::Text, muted);
    calendar->setPalette(palette);
    calendar->setAutoFillBackground(true);

    for (QAbstractItemView *view : calendar->findChildren<QAbstractItemView *>()) {
        view->setPalette(palette);
        if (view->viewport() != nullptr) {
            view->viewport()->setPalette(palette);
            view->viewport()->setAutoFillBackground(true);
        }
    }

    QWidget *popup = calendar->parentWidget();
    if (popup != nullptr
        && QLatin1String(popup->metaObject()->className())
               == QLatin1String("QCalendarPopup")) {
        QPalette popupPalette = popup->palette();
        popupPalette.setColor(QPalette::Window, background);
        popupPalette.setColor(QPalette::Base, background);
        popup->setPalette(popupPalette);
        popup->setAutoFillBackground(true);
        popup->setStyleSheet(
            QStringLiteral("background-color: %1;").arg(background.name()));
    }

    calendar->setStyleSheet(
        QStringLiteral(
            "QCalendarWidget { background-color: %1; color: %4; }"
            "QCalendarWidget QWidget { background-color: %1; color: %4; }"
            "QCalendarWidget QWidget#qt_calendar_navigationbar { background-color: %3; }"
            "QCalendarWidget QAbstractItemView:enabled { background-color: %2; color: %4;"
            " selection-background-color: %5; selection-color: %6; outline: none; }"
            "QCalendarWidget QAbstractItemView:disabled { color: %7; }"
            "QCalendarWidget QToolButton { background: transparent; border: none;"
            " border-radius: 6px; padding: 4px 6px; color: %4; }"
            "QCalendarWidget QToolButton:hover { background-color: %5; }"
            "QCalendarWidget QSpinBox { background-color: %2; color: %4;"
            " border: 1px solid %5; border-radius: 6px; }")
            .arg(background.name(), base.name(), navigation.name(), text.name(),
                 selected.name(), selectedText.name(), muted.name(QColor::HexArgb)));
}

/// @brief 计划时间对话框：精确时间 + 今晚/明早快捷项。
bool askScheduleTime(QWidget *parent, QDateTime *result)
{
    QDialog dialog(parent);
    // 这个二级弹窗是局部构造的，没有对象名时只能落到通用 QDialog 规则；
    // 日历/时间编辑控件仍会退回系统白底。给它独立对象名后按主题精确覆盖。
    dialog.setObjectName(QStringLiteral("ScheduleDownloadDialog"));
    dialog.setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    // 局部 QDialog 不会自动登记原生标题栏主题；不显式应用时标题栏会保留
    // 系统白底黑字，和暗色弹窗主体形成明显割裂。
    ThemeManager::instance().applyWindowChrome(&dialog);
    dialog.setWindowTitle(QObject::tr("计划下载"));
    dialog.setMinimumWidth(360);
    auto *layout = new QVBoxLayout(&dialog);
    auto *tip = new QLabel(
        QObject::tr("到点后才加入下载队列；并发槽位有空时自动开始。"), &dialog);
    tip->setWordWrap(true);
    layout->addWidget(tip);

    QDateTime initial = QDateTime::currentDateTime().addSecs(30 * 60);
    initial.setTime(QTime(initial.time().hour(), initial.time().minute()));
    auto *edit = new QDateTimeEdit(initial, &dialog);
    edit->setCalendarPopup(true);
    edit->setDisplayFormat(QStringLiteral("yyyy-MM-dd HH:mm"));
    applyScheduleCalendarTheme(edit);
    layout->addWidget(edit);

    auto *quick = new QHBoxLayout;
    auto *tonight = new QPushButton(QObject::tr("今晚 22:00"), &dialog);
    auto *tomorrow = new QPushButton(QObject::tr("明早 07:00"), &dialog);
    quick->addWidget(tonight);
    quick->addWidget(tomorrow);
    quick->addStretch(1);
    layout->addLayout(quick);

    QObject::connect(tonight, &QPushButton::clicked, edit, [edit] {
        QDateTime at(QDate::currentDate(), QTime(22, 0));
        if (at <= QDateTime::currentDateTime())
            at = at.addDays(1);
        edit->setDateTime(at);
    });
    QObject::connect(tomorrow, &QPushButton::clicked, edit, [edit] {
        edit->setDateTime(QDateTime(QDate::currentDate().addDays(1), QTime(7, 0)));
    });

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         &dialog);
    // 按钮盒默认取平台本地化；当前运行环境未加载 Qt 翻译时会显示英文
    // OK/Cancel，和全中文界面不一致，这里显式固定中文文案。
    if (auto *ok = buttons->button(QDialogButtonBox::Ok))
        ok->setText(QObject::tr("确定"));
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel))
        cancel->setText(QObject::tr("取消"));
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted)
        return false;
    *result = edit->dateTime();
    if (result->isValid() && *result <= QDateTime::currentDateTime()) {
        QMessageBox::warning(parent, QObject::tr("计划下载"),
                             QObject::tr("计划开始时间必须晚于当前时间。"));
        return false;
    }
    return result->isValid();
}

} // namespace

/// @brief 构建下载管理器窗口并连接 DownloadManager 的变更信号。
DownloadManagerDialog::DownloadManagerDialog(DownloadManager *manager, QWidget *parent)
    : QDialog(parent)
    , m_manager(manager)
    , ui(new Ui::DownloadManagerDialog)
{
    MVP_LOG_INFO(lcDownloadManagerDialog) << "初始化下载管理器窗口";
    ui->setupUi(this);
    m_tree = ui->downloadManagerTree;
    // 下载列表是两级的“分组 + 任务”，但不需要树干分支列：Windows 上
    // QTreeWidget 即使行内没有箭头，也会在每行左侧保留 branch/indent 区域，
    // 浅色主题下显示成一块白色占位符。缩进归零后分支区消失，分组行仍可
    // 通过双击展开/收起。
    m_tree->setRootIsDecorated(false);
    m_tree->setIndentation(0);
    m_tree->setItemsExpandable(true);
    m_tree->setExpandsOnDoubleClick(true);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    // 默认 InternalMove 会移动源行并在重建刷新时丢任务；这里只允许自绘拖拽，
    // 真正排序交给 DownloadManager::moveJobs()。
    m_tree->setDragEnabled(false);
    m_tree->setAcceptDrops(true);
    m_tree->viewport()->setAcceptDrops(true);
    m_tree->viewport()->installEventFilter(this);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree->setHeaderLabels({tr("名称"), tr("状态"), tr("进度"), tr("速度"),
                             tr("大小"), tr("保存位置")});
    m_summary = ui->label_downloadSummary;
    m_statusLabel = ui->label_downloadStatus;
    m_openFile = ui->btn_openFile;
    m_openFolder = ui->btn_openFolder;
    m_retry = ui->btn_retry;
    m_pause = ui->btn_pause;
    m_remove = ui->btn_downloadRemove;
    m_clearCompleted = ui->btn_clearCompleted;

    QFont titleFont = ui->downloadManagerTitle->font();
    titleFont.setPointSize(titleFont.pointSize() + 3);
    titleFont.setBold(true);
    ui->downloadManagerTitle->setFont(titleFont);

    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setAttribute(Qt::WA_StyledBackground, true);
    setWindowIcon(QApplication::windowIcon());
    ThemeManager::instance().applyWindowChrome(this);
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this,
            [this] {
                ThemeManager::instance().applyWindowChrome(this);
                applyHeaderStyle();
            });

    m_tree->header()->setStretchLastSection(true);
    m_tree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(5, QHeaderView::Stretch);
    applyHeaderStyle();

    const QString baseHint =
        MediaRemux::isAvailable()
            ? tr("音乐和影视都先下载到应用暂存区，完成后发布到下载目录；HLS 分片会合并后用内置 FFmpeg 无损转成 MP4。")
            : tr("音乐和影视都先下载到应用暂存区，完成后发布到下载目录；HLS 分片会合并成一个 TS 文件（当前未找到 FFmpeg，不转 MP4）。");
    ui->downloadManagerHint->setText(
        baseHint
        + tr("支持 Ctrl/Shift 多选和拖拽排队；下载中可暂停并保留进度，“停止选中”会删除未完成部分。"));

    // 在按钮行上方插入限速/计划工具栏；不改 .ui 的既有按钮命名，避免
    // 生成头文件与现有初始化逻辑大面积变动。
    auto *extra = new QHBoxLayout;
    extra->setSpacing(8);
    auto *speedLabel = new QLabel(tr("全局限速"), this);
    m_speedCombo = new QComboBox(this);
    m_speedCombo->setMinimumWidth(110);
    struct SpeedOption {
        QString label;
        qint64 bytesPerSecond;
    };
    const QVector<SpeedOption> options = {
        {tr("不限速"), 0},
        {tr("256 KB/s"), 256LL * 1024},
        {tr("512 KB/s"), 512LL * 1024},
        {tr("1 MB/s"), 1LL * 1024 * 1024},
        {tr("2 MB/s"), 2LL * 1024 * 1024},
        {tr("5 MB/s"), 5LL * 1024 * 1024},
        {tr("10 MB/s"), 10LL * 1024 * 1024},
    };
    for (const SpeedOption &option : options)
        m_speedCombo->addItem(option.label, QVariant::fromValue(option.bytesPerSecond));
    const qint64 savedBps = qint64(AppSettings::downloadSpeedLimitKBps()) * 1024;
    int savedIndex = -1;
    for (int i = 0; i < m_speedCombo->count(); ++i) {
        if (m_speedCombo->itemData(i).toLongLong() == savedBps) {
            savedIndex = i;
            break;
        }
    }
    if (savedIndex < 0 && savedBps > 0) {
        m_speedCombo->addItem(tr("自定义 %1 KB/s").arg(savedBps / 1024),
                              QVariant::fromValue(savedBps));
        savedIndex = m_speedCombo->count() - 1;
    }
    if (savedIndex < 0)
        savedIndex = 0;
    m_speedCombo->setCurrentIndex(savedIndex);

    m_scheduleButton = new QPushButton(tr("计划下载"), this);
    m_clearScheduleButton = new QPushButton(tr("取消计划"), this);
    m_resume = new QPushButton(tr("继续选中"), this);
    extra->addWidget(speedLabel);
    extra->addWidget(m_speedCombo);
    extra->addSpacing(10);
    extra->addWidget(m_scheduleButton);
    extra->addWidget(m_clearScheduleButton);
    extra->addWidget(m_resume);
    extra->addStretch(1);
    const int buttonsIndex = ui->layout_downloadRoot->indexOf(ui->layout_downloadButtons);
    ui->layout_downloadRoot->insertLayout(qMax(0, buttonsIndex), extra);

    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (m_manager == nullptr || index < 0)
            return;
        const qint64 bps = m_speedCombo->itemData(index).toLongLong();
        m_manager->setSpeedLimitBytesPerSecond(bps);
        AppSettings::setDownloadSpeedLimitKBps(int(qBound<qint64>(0, bps / 1024,
                                                                  qint64(1048576))));
    });
    connect(m_scheduleButton, &QPushButton::clicked, this,
            &DownloadManagerDialog::scheduleSelected);
    connect(m_clearScheduleButton, &QPushButton::clicked, this,
            &DownloadManagerDialog::clearScheduleSelected);
    connect(m_resume, &QPushButton::clicked, this,
            &DownloadManagerDialog::resumeSelected);

    connect(m_tree, &QTreeWidget::itemSelectionChanged, this,
            &DownloadManagerDialog::updateButtons);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this,
            &DownloadManagerDialog::showContextMenu);
    connect(m_openFile, &QPushButton::clicked, this,
            &DownloadManagerDialog::openSelectedFile);
    connect(m_openFolder, &QPushButton::clicked, this,
            &DownloadManagerDialog::openSelectedFolder);
    connect(m_retry, &QPushButton::clicked, this,
            &DownloadManagerDialog::retrySelected);
    connect(m_pause, &QPushButton::clicked, this,
            &DownloadManagerDialog::pauseSelected);
    connect(m_remove, &QPushButton::clicked, this,
            &DownloadManagerDialog::removeSelected);
    connect(m_clearCompleted, &QPushButton::clicked, this,
            &DownloadManagerDialog::clearCompleted);
    connect(ui->btn_close, &QPushButton::clicked, this, &QDialog::close);

    if (m_manager != nullptr) {
        connect(m_manager, &DownloadManager::jobsChanged, this, [this] {
            // 拖拽期间不重建树：QDrag 会跑事件循环，下载进度刷新会打断拖拽。
            if (m_dragActive) {
                m_pendingRebuild = true;
                return;
            }
            rebuild();
        });
    }

    rebuild();
}

DownloadManagerDialog::~DownloadManagerDialog()
{
    delete ui;
}

/// @brief 按当前明暗主题重设树表头样式。
void DownloadManagerDialog::applyHeaderStyle()
{
    if (m_tree == nullptr || m_tree->header() == nullptr)
        return;

    const bool dark =
        ThemeManager::instance().current().fadeColor.lightness() < 128;
    const QColor background = dark ? QColor(0x1b, 0x21, 0x40)
                                   : QColor(0xe7, 0xec, 0xff);
    const QColor text = dark ? QColor(0xef, 0xf3, 0xff)
                             : QColor(0x22, 0x28, 0x4a);
    const QColor border = dark ? QColor(160, 190, 255, 52)
                               : QColor(80, 110, 200, 38);

    auto *header = m_tree->header();
    header->setStyleSheet(
        QStringLiteral(
            "QHeaderView { background-color: %1; border: none; }"
            "QHeaderView::section {"
            " background-color: %1; color: %2; border: none;"
            " border-right: 1px solid %3; border-bottom: 1px solid %3;"
            " padding: 8px 10px; font-weight: 600; }")
            .arg(background.name(), text.name(), border.name(QColor::HexArgb)));
    QPalette palette = header->palette();
    palette.setColor(QPalette::Button, background);
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::Window, background);
    palette.setColor(QPalette::WindowText, text);
    header->setPalette(palette);
    header->setAutoFillBackground(true);
    header->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    header->setHighlightSections(false);
}

void DownloadManagerDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    ThemeManager::instance().applyWindowChrome(this);
}

void DownloadManagerDialog::setStatusMessage(const QString &text)
{
    if (m_statusLabel == nullptr)
        return;
    m_statusLabel->setText(text);
    m_statusLabel->setToolTip(text);
    m_statusLabel->setVisible(!text.isEmpty());
}

/// @brief 依据 DownloadManager 的当前任务快照重建整棵树。
/// @note 重建前保存全部选中 id（多选），重建后按 id 恢复；下载进度刷新
///       不能把用户正在批量操作的选区清掉。
void DownloadManagerDialog::rebuild()
{
    if (m_manager == nullptr)
        return;

    if (!m_dragActive) {
        m_selectedIds.clear();
        for (const QString &id : selectedIds())
            m_selectedIds.insert(id);
        const QTreeWidgetItem *current = m_tree->currentItem();
        m_currentId = current != nullptr
            ? current->data(0, Qt::UserRole).toString()
            : QString();
    } else {
        return;
    }

    {
    const QSignalBlocker blocker(m_tree);
    m_tree->clear();

    QVector<DownloadJob> active;
    QVector<DownloadJob> completed;
    for (const DownloadJob &job : m_manager->jobs()) {
        if (job.status == DownloadJob::Status::Completed)
            completed.append(job);
        else
            active.append(job);
    }

    qint64 totalSpeed = 0;
    for (const DownloadJob &job : active) {
        if (job.status == DownloadJob::Status::Downloading)
            totalSpeed += job.bytesPerSecond;
    }
    m_summary->setText(tr("未完成 %1 个 · 已完成 %2 个 · 总速度 %3 · 普通任务退出后自动续传，快照任务不会")
                            .arg(active.size())
                            .arg(completed.size())
                            .arg(speedText(totalSpeed)));

    auto makeGroup = [this](const QString &text, const QString &kind) {
        auto *group = new QTreeWidgetItem(m_tree);
        group->setFirstColumnSpanned(true);
        group->setFlags(Qt::ItemIsEnabled);
        group->setData(0, kGroupRole, kind);
        QFont font = group->font(0);
        font.setBold(true);
        group->setFont(0, font);
        group->setText(0, text);
        group->setExpanded(true);
        return group;
    };

    QTreeWidgetItem *currentRow = nullptr;
    auto addJob = [this, &currentRow](QTreeWidgetItem *group, const DownloadJob &job) {
        auto *row = new QTreeWidgetItem(group);
        row->setData(0, Qt::UserRole, job.id);
        row->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        row->setText(0, job.item.title);
        row->setToolTip(0, job.item.title);
        row->setText(1, job.statusText());
        row->setToolTip(1, job.statusText());
        const QString speed = job.status == DownloadJob::Status::Downloading
            ? speedText(job.bytesPerSecond)
            : QStringLiteral("—");
        row->setText(3, speed);
        row->setToolTip(3, speed);
        row->setText(4, sizeText(job));
        const QString path = QFileInfo(job.filePath).absoluteFilePath();
        row->setText(5, path);
        row->setToolTip(5, path);

        auto *bar = new QProgressBar(m_tree);
        // 进度条只用于展示；让鼠标事件穿透到 viewport，否则按在进度列
        // 无法起拖，也无法用 Ctrl/Shift 在整行任意位置多选。
        bar->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        bar->setRange(0, 100);
        bar->setValue(job.percent());
        bar->setTextVisible(true);
        bar->setFormat(QStringLiteral("%1%").arg(job.percent()));
        bar->setMinimumWidth(150);
        m_tree->setItemWidget(row, 2, bar);

        if (m_selectedIds.contains(job.id))
            row->setSelected(true);
        if (job.id == m_currentId)
            currentRow = row;
    };

    if (active.isEmpty()) {
        auto *group = makeGroup(tr("正在下载 / 未完成 (0)"), QStringLiteral("active"));
        auto *empty = new QTreeWidgetItem(group);
        empty->setText(0, tr("暂无未完成的下载"));
        empty->setFlags(Qt::ItemIsEnabled);
        empty->setFirstColumnSpanned(true);
    } else {
        auto *group = makeGroup(tr("正在下载 / 未完成 (%1)").arg(active.size()),
                                QStringLiteral("active"));
        for (const DownloadJob &job : active)
            addJob(group, job);
    }

    if (!completed.isEmpty()) {
        auto *group = makeGroup(tr("下载完成 (%1)").arg(completed.size()),
                                kCompletedGroup);
        for (const DownloadJob &job : completed)
            addJob(group, job);
    }

    if (currentRow != nullptr)
        m_tree->setCurrentItem(currentRow, 0, QItemSelectionModel::NoUpdate);
    }

    updateButtons();
}

/// @brief 按当前选中集合启用按钮；多选时批量操作。
void DownloadManagerDialog::updateButtons()
{
    const QStringList ids = selectedIds();
    bool anyDownloading = false;
    bool anyPaused = false;
    bool anyFailed = false;
    bool anyCompleted = false;
    bool anyUnfinished = false;
    bool allCompleted = !ids.isEmpty();
    bool anyScheduled = false;
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyPaused = anyPaused || job->status == DownloadJob::Status::Paused;
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
        anyCompleted = anyCompleted || job->status == DownloadJob::Status::Completed;
        anyUnfinished = anyUnfinished || job->status != DownloadJob::Status::Completed;
        allCompleted = allCompleted && job->status == DownloadJob::Status::Completed;
        anyScheduled = anyScheduled || job->scheduledAt.isValid();
    }

    const bool single = ids.size() == 1;
    const DownloadJob *job = single ? jobById(ids.first()) : nullptr;
    m_openFile->setEnabled(job != nullptr
                           && job->status == DownloadJob::Status::Completed
                           && QFileInfo::exists(job->filePath));
    m_openFolder->setEnabled(job != nullptr && !job->filePath.isEmpty());
    m_retry->setEnabled(anyFailed);
    m_pause->setEnabled(anyDownloading);
    m_resume->setEnabled(anyPaused);
    m_pause->setText(ids.size() > 1 ? tr("暂停选中") : tr("暂停下载"));
    m_remove->setEnabled(!ids.isEmpty());
    m_remove->setText(allCompleted ? tr("移除记录") : tr("停止选中"));
    m_scheduleButton->setEnabled(anyUnfinished);
    m_clearScheduleButton->setEnabled(anyScheduled);

    bool hasCompleted = false;
    for (const DownloadJob &entry : m_manager->jobs()) {
        if (entry.status == DownloadJob::Status::Completed) {
            hasCompleted = true;
            break;
        }
    }
    m_clearCompleted->setEnabled(hasCompleted);
    Q_UNUSED(anyCompleted)
}

QStringList DownloadManagerDialog::selectedIds() const
{
    QStringList ids;
    const QList<QTreeWidgetItem *> items = m_tree->selectedItems();
    for (const QTreeWidgetItem *item : items) {
        const QString id = item->data(0, Qt::UserRole).toString();
        if (!id.isEmpty() && !ids.contains(id))
            ids.append(id);
    }
    return ids;
}

QStringList DownloadManagerDialog::selectedIdsWithStatus(DownloadJob::Status status) const
{
    QStringList ids;
    for (const QString &id : selectedIds()) {
        const DownloadJob *job = jobById(id);
        if (job != nullptr && job->status == status)
            ids.append(id);
    }
    return ids;
}

const DownloadJob *DownloadManagerDialog::jobById(const QString &id) const
{
    if (m_manager == nullptr || id.isEmpty())
        return nullptr;
    for (const DownloadJob &job : m_manager->jobs()) {
        if (job.id == id)
            return &job;
    }
    return nullptr;
}

const DownloadJob *DownloadManagerDialog::selectedJob() const
{
    const QTreeWidgetItem *item = m_tree->currentItem();
    if (item == nullptr)
        return nullptr;
    return jobById(item->data(0, Qt::UserRole).toString());
}

QString DownloadManagerDialog::jobIdAt(const QPoint &pos) const
{
    const QTreeWidgetItem *item = m_tree->itemAt(pos);
    if (item == nullptr)
        return QString();
    return item->data(0, Qt::UserRole).toString();
}

/// @brief 记录按下位置，移动超过阈值后启动私有 MIME 拖拽。
bool DownloadManagerDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_tree->viewport())
        return QDialog::eventFilter(watched, event);

    switch (event->type()) {
    case QEvent::MouseButtonPress: {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton) {
            m_pressPos = mouse->position().toPoint();
            m_pressId = jobIdAt(m_pressPos);
        }
        break;
    }
    case QEvent::MouseButtonRelease:
        m_pressId.clear();
        break;
    case QEvent::MouseMove: {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if ((mouse->buttons() & Qt::LeftButton) && !m_pressId.isEmpty()
            && !m_dragActive
            && (mouse->position().toPoint() - m_pressPos).manhattanLength()
                   >= QApplication::startDragDistance()) {
            beginDrag();
            return true;
        }
        break;
    }
    case QEvent::DragEnter:
    case QEvent::DragMove: {
        auto *drag = static_cast<QDragMoveEvent *>(event);
        if (drag->mimeData()->hasFormat(kJobMime)) {
            drag->acceptProposedAction();
            return true;
        }
        break;
    }
    case QEvent::Drop: {
        auto *drop = static_cast<QDropEvent *>(event);
        if (drop->mimeData()->hasFormat(kJobMime)) {
            bool accepted = false;
            handleDrop(drop->position().toPoint(), &accepted);
            if (accepted)
                drop->acceptProposedAction();
            else
                drop->ignore();
            return true;
        }
        break;
    }
    default:
        break;
    }
    return QDialog::eventFilter(watched, event);
}

/// @brief 启动队列拖拽；只允许未完成任务，完成记录保持在尾部。
void DownloadManagerDialog::beginDrag()
{
    if (m_manager == nullptr || m_pressId.isEmpty())
        return;
    QStringList ids = selectedIds();
    if (ids.isEmpty() || !ids.contains(m_pressId))
        ids = {m_pressId};

    m_dragIds.clear();
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job != nullptr && job->status != DownloadJob::Status::Completed)
            m_dragIds.append(id);
    }
    if (m_dragIds.isEmpty())
        return;

    m_dragActive = true;
    m_pendingRebuild = false;
    QDrag drag(m_tree);
    auto *mime = new QMimeData;
    mime->setData(kJobMime, QByteArrayLiteral("mvp-download-jobs"));
    drag.setMimeData(mime);
    drag.exec(Qt::MoveAction);
    finishDrag();
}

void DownloadManagerDialog::finishDrag()
{
    m_dragActive = false;
    m_dragIds.clear();
    if (m_pendingRebuild) {
        m_pendingRebuild = false;
        rebuild();
    }
}

/// @brief 把拖拽行插入目标行之前；目标为空时放到未完成队列末尾。
void DownloadManagerDialog::handleDrop(const QPoint &pos, bool *accepted)
{
    *accepted = false;
    if (m_manager == nullptr || m_dragIds.isEmpty())
        return;

    QTreeWidgetItem *item = m_tree->itemAt(pos);
    if (item != nullptr && item->data(0, kGroupRole).toString() == kCompletedGroup)
        return;

    QString beforeId;
    if (item != nullptr) {
        const QString id = item->data(0, Qt::UserRole).toString();
        if (id.isEmpty()) {
            // 落在分组标题上：插到该组第一行之前；空组视为末尾。
            if (item->childCount() > 0)
                beforeId = item->child(0)->data(0, Qt::UserRole).toString();
        } else {
            const QRect rect = m_tree->visualItemRect(item);
            if (pos.y() > rect.center().y()) {
                QTreeWidgetItem *parent = item->parent();
                if (parent != nullptr) {
                    const int next = parent->indexOfChild(item) + 1;
                    if (next < parent->childCount())
                        beforeId = parent->child(next)->data(0, Qt::UserRole).toString();
                }
            } else {
                beforeId = id;
            }
        }
    }

    // 不能插到自己身上；这种情况按“放到末尾”处理。
    if (m_dragIds.contains(beforeId))
        beforeId.clear();

    *accepted = m_manager->moveJobs(m_dragIds, beforeId);
    if (*accepted)
        m_pendingRebuild = true;
}

/// @brief 给选中的未完成任务设置计划开始时间。
void DownloadManagerDialog::scheduleSelected()
{
    if (m_manager == nullptr)
        return;
    QStringList ids;
    for (const QString &id : selectedIds()) {
        const DownloadJob *job = jobById(id);
        if (job != nullptr && job->status != DownloadJob::Status::Completed)
            ids.append(id);
    }
    if (ids.isEmpty())
        return;
    QDateTime at;
    if (!askScheduleTime(this, &at))
        return;
    const int count = m_manager->scheduleJobs(ids, at);
    if (count > 0) {
        setStatusMessage(tr("已计划 %1 个任务在 %2 开始")
                             .arg(count)
                             .arg(at.toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
    }
    rebuild();
}

/// @brief 清除选中任务的计划时间，回到普通等待队列。
void DownloadManagerDialog::clearScheduleSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->clearSchedules(selectedIds());
    if (count > 0)
        setStatusMessage(tr("已取消 %1 个任务的计划时间").arg(count));
    rebuild();
}

/// @brief 选中行右键菜单：提供批量暂停/继续/重试/计划/移除。
void DownloadManagerDialog::showContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = m_tree->itemAt(pos);
    const QString id = item != nullptr ? item->data(0, Qt::UserRole).toString() : QString();
    if (!id.isEmpty() && !item->isSelected()) {
        {
            const QSignalBlocker blocker(m_tree);
            m_tree->clearSelection();
            item->setSelected(true);
            m_tree->setCurrentItem(item);
        }
        updateButtons();
    }

    bool anyDownloading = false;
    bool anyPaused = false;
    bool anyFailed = false;
    bool anyUnfinished = false;
    bool anyScheduled = false;
    for (const QString &selectedId : selectedIds()) {
        const DownloadJob *job = jobById(selectedId);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyPaused = anyPaused || job->status == DownloadJob::Status::Paused;
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
        anyUnfinished = anyUnfinished || job->status != DownloadJob::Status::Completed;
        anyScheduled = anyScheduled || job->scheduledAt.isValid();
    }
    if (!anyDownloading && !anyPaused && !anyFailed && !anyUnfinished)
        return;

    QMenu menu(this);
    auto *pauseAction = menu.addAction(tr("暂停选中"));
    pauseAction->setEnabled(anyDownloading);
    connect(pauseAction, &QAction::triggered, this, &DownloadManagerDialog::pauseSelected);
    auto *resumeAction = menu.addAction(tr("继续选中"));
    resumeAction->setEnabled(anyPaused);
    connect(resumeAction, &QAction::triggered, this, &DownloadManagerDialog::resumeSelected);
    auto *retryAction = menu.addAction(tr("重试失败"));
    retryAction->setEnabled(anyFailed);
    connect(retryAction, &QAction::triggered, this, &DownloadManagerDialog::retrySelected);
    menu.addSeparator();
    auto *scheduleAction = menu.addAction(tr("计划下载…"));
    scheduleAction->setEnabled(anyUnfinished);
    connect(scheduleAction, &QAction::triggered, this,
            &DownloadManagerDialog::scheduleSelected);
    auto *clearScheduleAction = menu.addAction(tr("取消计划"));
    clearScheduleAction->setEnabled(anyScheduled);
    connect(clearScheduleAction, &QAction::triggered, this,
            &DownloadManagerDialog::clearScheduleSelected);
    menu.addSeparator();
    connect(menu.addAction(tr("移除 / 停止选中")), &QAction::triggered, this,
            &DownloadManagerDialog::removeSelected);
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void DownloadManagerDialog::openSelectedFile()
{
    const DownloadJob *job = selectedJob();
    if (job == nullptr)
        return;
    if (!QFileInfo::exists(job->filePath)) {
        QMessageBox::warning(this, tr("文件不存在"),
                             tr("下载文件已被移动或删除：\n%1").arg(job->filePath));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(job->filePath));
}

void DownloadManagerDialog::openSelectedFolder()
{
    const DownloadJob *job = selectedJob();
    if (job == nullptr || job->filePath.isEmpty())
        return;
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(QFileInfo(job->filePath).absolutePath()));
}

/// @brief 批量重试失败任务；快照任务统一询问一次。
void DownloadManagerDialog::retrySelected()
{
    if (m_manager == nullptr)
        return;
    const QStringList ids = selectedIdsWithStatus(DownloadJob::Status::Failed);
    if (ids.isEmpty())
        return;

    QStringList snapshotIds;
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job != nullptr && job->needsSnapshotConsent)
            snapshotIds.append(id);
    }
    bool forceSnapshot = false;
    if (!snapshotIds.isEmpty()) {
        const QString text =
            tr("选中的任务里有 %1 个播放列表没有 #EXT-X-ENDLIST，可能是直播或仍在更新。\n\n"
               "普通重试仍会失败。是否对它们按当前可见分片强制下载？\n"
               "结果只是快照，可能不完整，且不会跨启动续传。")
                .arg(snapshotIds.size());
        if (QMessageBox::question(this, tr("按当前分片强制下载"), text,
                                  QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No)
            != QMessageBox::Yes) {
            forceSnapshot = false;
        } else {
            forceSnapshot = true;
        }
    }

    int count = 0;
    for (const QString &id : ids) {
        const bool snapshot = snapshotIds.contains(id);
        if (snapshot && !forceSnapshot)
            continue;
        if (m_manager->retryJob(id, snapshot))
            ++count;
    }
    MVP_LOG_INFO(lcDownloadManagerDialog) << "批量重试下载任务" << count;
    rebuild();
}

void DownloadManagerDialog::pauseSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->pauseJobs(selectedIdsWithStatus(
        DownloadJob::Status::Downloading));
    if (count > 0)
        setStatusMessage(tr("已暂停 %1 个下载任务").arg(count));
    rebuild();
}

void DownloadManagerDialog::resumeSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->resumeJobs(selectedIdsWithStatus(
        DownloadJob::Status::Paused));
    if (count > 0)
        setStatusMessage(tr("已继续 %1 个下载任务").arg(count));
    rebuild();
}

/// @brief 批量移除选中记录；已完成只移除记录，未完成会删半成品。
void DownloadManagerDialog::removeSelected()
{
    if (m_manager == nullptr)
        return;
    const QStringList ids = selectedIds();
    if (ids.isEmpty())
        return;

    bool hasUnfinished = false;
    bool hasCompleted = false;
    int unfinishedCount = 0;
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job == nullptr)
            continue;
        if (job->status == DownloadJob::Status::Completed) {
            hasCompleted = true;
        } else {
            hasUnfinished = true;
            ++unfinishedCount;
        }
    }
    const QString text = hasUnfinished
        ? (hasCompleted
               ? tr("将停止 %1 个未完成任务并删除其半成品；已完成记录只移除记录、保留文件。确定继续？")
                     .arg(unfinishedCount)
               : tr("停止选中的 %1 个任务会删除尚未完成的部分和暂存文件，且不能继续。确定停止？")
                     .arg(unfinishedCount))
        : tr("只移除选中的 %1 条下载记录，磁盘上的文件不会删除。确定继续？").arg(ids.size());
    if (QMessageBox::question(this,
                              hasUnfinished ? tr("停止下载") : tr("移除下载记录"),
                              text)
        != QMessageBox::Yes) {
        return;
    }

    m_selectedIds.clear();
    m_currentId.clear();
    // 确认框会跑嵌套事件循环，期间任务列表可能刷新；只使用提前复制的 id。
    const int count = m_manager->removeJobs(ids);
    MVP_LOG_INFO(lcDownloadManagerDialog) << "批量移除下载任务" << count;
    rebuild();
}

void DownloadManagerDialog::clearCompleted()
{
    if (m_manager == nullptr)
        return;
    if (QMessageBox::question(
            this, tr("清空已完成"),
            tr("只清空下载记录，已经下载的文件不会删除。确定继续？"))
        != QMessageBox::Yes) {
        return;
    }
    MVP_LOG_INFO(lcDownloadManagerDialog) << "清空已完成下载记录";
    m_manager->clearCompleted();
    rebuild();
}
