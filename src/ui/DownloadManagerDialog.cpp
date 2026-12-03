/// @file DownloadManagerDialog.cpp
/// @brief “下载与缓存”窗口的数据绑定、双页签、批量操作与队列拖拽实现。
#include "ui/DownloadManagerDialog.h"
#include "ui_DownloadManagerDialog.h"

#include "download/DownloadManager.h"
#include "download/MediaRemux.h"
#include "settings/AppSettings.h"
#include "ui/CacheCenterDialog.h"
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include <QAction>
#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QColor>
#include <QDesktopServices>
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
#include <QTabWidget>
#include <QToolButton>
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

} // namespace

/// @brief 构建“下载与缓存”窗口，并把缓存内容页嵌入第二个页签。
DownloadManagerDialog::DownloadManagerDialog(DownloadManager *manager,
                                             DownloadController *downloads,
                                             QWidget *parent)
    : QDialog(parent)
    , m_manager(manager)
    , ui(new Ui::DownloadManagerDialog)
{
    MVP_LOG_INFO(lcDownloadManagerDialog) << "初始化下载与缓存窗口";
    ui->setupUi(this);
    m_tabs = ui->tab_main;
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
    m_primary = ui->btn_primaryAction;
    m_remove = ui->btn_downloadRemove;
    m_more = ui->btn_moreActions;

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

    // 页签二承载原来的“缓存与内容中心”，只共用窗口入口和主题，
    // 不改缓存条目的列和操作语义。
    m_cachePage = new CacheCenterWidget(downloads, this);
    ui->layout_cachePage->addWidget(m_cachePage);
    connect(m_cachePage, &CacheCenterWidget::entriesChanged, this,
            &DownloadManagerDialog::updateTabLabels);

    m_speedCombo = ui->combo_speed;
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

    connect(m_speedCombo, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (m_manager == nullptr || index < 0)
            return;
        const qint64 bps = m_speedCombo->itemData(index).toLongLong();
        m_manager->setSpeedLimitBytesPerSecond(bps);
        AppSettings::setDownloadSpeedLimitKBps(int(qBound<qint64>(0, bps / 1024,
                                                                  qint64(1048576))));
    });

    // 下载页底部只留“当前最可能用到的动作 + 危险动作 + 更多”，
    // 打开文件/目录、清空已完成等低频操作收进菜单，避免按钮铺满一行。
    auto *moreMenu = new QMenu(m_more);
    m_openFileAction = moreMenu->addAction(tr("打开文件"));
    m_openFolderAction = moreMenu->addAction(tr("打开目录"));
    moreMenu->addSeparator();
    m_retryAction = moreMenu->addAction(tr("重试失败"));
    m_clearCompletedAction = moreMenu->addAction(tr("清空已完成"));
    moreMenu->addSeparator();
    auto *closeAction = moreMenu->addAction(tr("关闭"));
    m_more->setMenu(moreMenu);

    connect(m_primary, &QPushButton::clicked, this,
            &DownloadManagerDialog::handlePrimaryAction);
    connect(m_remove, &QPushButton::clicked, this,
            &DownloadManagerDialog::removeSelected);
    connect(m_openFileAction, &QAction::triggered, this,
            &DownloadManagerDialog::openSelectedFile);
    connect(m_openFolderAction, &QAction::triggered, this,
            &DownloadManagerDialog::openSelectedFolder);
    connect(m_retryAction, &QAction::triggered, this,
            &DownloadManagerDialog::retrySelected);
    connect(m_clearCompletedAction, &QAction::triggered, this,
            &DownloadManagerDialog::clearCompleted);
    connect(closeAction, &QAction::triggered, this, &QDialog::close);

    connect(m_tree, &QTreeWidget::itemSelectionChanged, this,
            &DownloadManagerDialog::updateButtons);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this,
            &DownloadManagerDialog::showContextMenu);
    connect(m_tabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 1 && m_cachePage != nullptr)
            m_cachePage->refresh();
        updateTabLabels();
    });

    if (m_manager != nullptr) {
        connect(m_manager, &DownloadManager::jobsChanged, this, [this] {
            // 拖拽期间不重建树：QDrag 会跑事件循环，下载进度刷新会打断拖拽。
            if (m_dragActive) {
                m_pendingRebuild = true;
                return;
            }
            refreshJobs();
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
    if (m_cachePage != nullptr && m_tabs != nullptr && m_tabs->currentIndex() == 1)
        m_cachePage->refresh();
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
    // 结构重建只在任务增删或完成分组变化时发生；批量构建期间关掉重绘，
    // 避免每插一行就触发一次布局和表头 ResizeToContents。
    const bool treeUpdates = m_tree->updatesEnabled();
    const bool viewportUpdates = m_tree->viewport()->updatesEnabled();
    m_tree->setUpdatesEnabled(false);
    m_tree->viewport()->setUpdatesEnabled(false);
    m_jobRows.clear();
    m_jobBars.clear();
    m_activeGroup = nullptr;
    m_completedGroup = nullptr;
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
        m_jobRows.insert(job.id, row);
        m_jobBars.insert(job.id, bar);

        if (m_selectedIds.contains(job.id))
            row->setSelected(true);
        if (job.id == m_currentId)
            currentRow = row;
    };

    if (active.isEmpty()) {
        m_activeGroup = makeGroup(tr("正在下载 / 未完成 (0)"), QStringLiteral("active"));
        auto *empty = new QTreeWidgetItem(m_activeGroup);
        empty->setText(0, tr("暂无未完成的下载"));
        empty->setFlags(Qt::ItemIsEnabled);
        empty->setFirstColumnSpanned(true);
    } else {
        m_activeGroup = makeGroup(tr("正在下载 / 未完成 (%1)").arg(active.size()),
                                  QStringLiteral("active"));
        for (const DownloadJob &job : active)
            addJob(m_activeGroup, job);
    }

    if (!completed.isEmpty()) {
        m_completedGroup = makeGroup(tr("下载完成 (%1)").arg(completed.size()),
                                     kCompletedGroup);
        for (const DownloadJob &job : completed)
            addJob(m_completedGroup, job);
    }

    if (currentRow != nullptr)
        m_tree->setCurrentItem(currentRow, 0, QItemSelectionModel::NoUpdate);
    m_tree->viewport()->setUpdatesEnabled(viewportUpdates);
    m_tree->setUpdatesEnabled(treeUpdates);
    }

    updateButtons();
    updateTabLabels();
}

/// @brief 只刷新已有行里的状态、进度和速度，避免进度变化触发整树重建。
/// @note 任务增删、进入/离开“下载完成”分组时才退回 rebuild()；普通进度和
///       速度变化只更新对应行，开销与已完成任务数量无关。
void DownloadManagerDialog::refreshJobs()
{
    if (m_manager == nullptr)
        return;

    const QVector<DownloadJob> &jobs = m_manager->jobs();
    bool structuralChange = m_jobRows.size() != jobs.size();
    if (!structuralChange) {
        for (const DownloadJob &job : jobs) {
            const auto rowIt = m_jobRows.constFind(job.id);
            if (rowIt == m_jobRows.cend()) {
                structuralChange = true;
                break;
            }
            const bool jobCompleted = job.status == DownloadJob::Status::Completed;
            const bool rowInExpectedGroup = jobCompleted
                ? (m_completedGroup != nullptr && rowIt.value()->parent() == m_completedGroup)
                : (m_activeGroup != nullptr && rowIt.value()->parent() == m_activeGroup);
            if (!rowInExpectedGroup) {
                structuralChange = true;
                break;
            }
        }
    }
    if (structuralChange) {
        rebuild();
        return;
    }

    int activeCount = 0;
    int completedCount = 0;
    qint64 totalSpeed = 0;
    bool statusChanged = false;
    for (const DownloadJob &job : jobs) {
        if (job.status == DownloadJob::Status::Completed) {
            ++completedCount;
            continue;
        }
        ++activeCount;
        if (job.status == DownloadJob::Status::Downloading)
            totalSpeed += job.bytesPerSecond;

        QTreeWidgetItem *row = m_jobRows.value(job.id, nullptr);
        if (row == nullptr) {
            rebuild();
            return;
        }

        const QString status = job.statusText();
        if (row->text(1) != status) {
            row->setText(1, status);
            row->setToolTip(1, status);
            statusChanged = true;
        }

        const QString speed = job.status == DownloadJob::Status::Downloading
            ? speedText(job.bytesPerSecond)
            : QStringLiteral("—");
        if (row->text(3) != speed) {
            row->setText(3, speed);
            row->setToolTip(3, speed);
        }

        const QString size = sizeText(job);
        if (row->text(4) != size)
            row->setText(4, size);

        const QString path = QFileInfo(job.filePath).absoluteFilePath();
        if (row->text(5) != path) {
            row->setText(5, path);
            row->setToolTip(5, path);
        }

        QProgressBar *bar = m_jobBars.value(job.id, nullptr);
        if (bar == nullptr) {
            rebuild();
            return;
        }
        const int percent = job.percent();
        if (bar->value() != percent) {
            bar->setValue(percent);
            bar->setFormat(QStringLiteral("%1%").arg(percent));
        }
    }

    m_summary->setText(tr("未完成 %1 个 · 已完成 %2 个 · 总速度 %3 · 普通任务退出后自动续传，快照任务不会")
                           .arg(activeCount)
                           .arg(completedCount)
                           .arg(speedText(totalSpeed)));

    // 只有状态变化才会影响按钮可用性和页签里的未完成计数；纯进度/速度
    // 变化不碰这两个函数，避免它们再遍历一次全部任务。
    if (statusChanged) {
        updateButtons();
        updateTabLabels();
    }
}

/// @brief 按当前选中集合启用按钮；多选时批量操作。
void DownloadManagerDialog::updateButtons()
{
    const QStringList ids = selectedIds();
    bool anyDownloading = false;
    bool anyPaused = false;
    bool anyFailed = false;
    bool allCompleted = !ids.isEmpty();
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyPaused = anyPaused || job->status == DownloadJob::Status::Paused;
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
        allCompleted = allCompleted && job->status == DownloadJob::Status::Completed;
    }

    const bool single = ids.size() == 1;
    const DownloadJob *job = single ? jobById(ids.first()) : nullptr;
    const bool fileExists = job != nullptr
        && job->status == DownloadJob::Status::Completed
        && QFileInfo::exists(job->filePath);

    m_openFileAction->setEnabled(fileExists);
    m_openFolderAction->setEnabled(job != nullptr && !job->filePath.isEmpty());
    m_retryAction->setEnabled(anyFailed);
    m_remove->setEnabled(!ids.isEmpty());
    m_remove->setText(allCompleted ? tr("移除记录") : tr("停止选中"));

    bool hasCompleted = false;
    for (const DownloadJob &entry : m_manager->jobs()) {
        if (entry.status == DownloadJob::Status::Completed) {
            hasCompleted = true;
            break;
        }
    }
    m_clearCompletedAction->setEnabled(hasCompleted);

    // 主按钮只呈现当前选区最可能执行的一个动作；其余批量操作仍在右键菜单，
    // 低频入口在“更多”里，避免同一行堆十几个按钮。
    m_primaryAction = PrimaryAction::None;
    m_primary->setEnabled(false);
    m_primary->setText(tr("选择任务"));
    if (anyFailed) {
        m_primaryAction = PrimaryAction::RetryFailed;
        m_primary->setText(tr("重试失败"));
        m_primary->setEnabled(true);
    } else if (anyDownloading) {
        m_primaryAction = PrimaryAction::Pause;
        m_primary->setText(ids.size() > 1 ? tr("暂停选中") : tr("暂停下载"));
        m_primary->setEnabled(true);
    } else if (anyPaused) {
        m_primaryAction = PrimaryAction::Resume;
        m_primary->setText(tr("继续选中"));
        m_primary->setEnabled(true);
    } else if (fileExists) {
        m_primaryAction = PrimaryAction::OpenFile;
        m_primary->setText(tr("打开文件"));
        m_primary->setEnabled(true);
    } else if (job != nullptr && job->status == DownloadJob::Status::Completed) {
        m_primaryAction = PrimaryAction::OpenFolder;
        m_primary->setText(tr("打开目录"));
        m_primary->setEnabled(true);
    }
}

/// @brief 更新两个页签上的实时计数。
void DownloadManagerDialog::updateTabLabels()
{
    if (m_tabs == nullptr)
        return;
    int unfinished = 0;
    if (m_manager != nullptr) {
        for (const DownloadJob &job : m_manager->jobs()) {
            if (job.status != DownloadJob::Status::Completed)
                ++unfinished;
        }
    }
    m_tabs->setTabText(0, tr("下载任务 (%1)").arg(unfinished));
    const int cacheEntries = m_cachePage != nullptr ? m_cachePage->entryCount() : 0;
    m_tabs->setTabText(1, tr("缓存内容 (%1)").arg(cacheEntries));
}

/// @brief 执行底部主按钮当前对应的动作。
void DownloadManagerDialog::handlePrimaryAction()
{
    switch (m_primaryAction) {
    case PrimaryAction::RetryFailed:
        retrySelected();
        break;
    case PrimaryAction::Pause:
        pauseSelected();
        break;
    case PrimaryAction::Resume:
        resumeSelected();
        break;
    case PrimaryAction::OpenFile:
        openSelectedFile();
        break;
    case PrimaryAction::OpenFolder:
        openSelectedFolder();
        break;
    case PrimaryAction::None:
        break;
    }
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

/// @brief 选中行右键菜单：提供批量暂停/继续/重试/移除。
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
    for (const QString &selectedId : selectedIds()) {
        const DownloadJob *job = jobById(selectedId);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyPaused = anyPaused || job->status == DownloadJob::Status::Paused;
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
        anyUnfinished = anyUnfinished || job->status != DownloadJob::Status::Completed;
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
    refreshJobs();
}

void DownloadManagerDialog::pauseSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->pauseJobs(selectedIdsWithStatus(
        DownloadJob::Status::Downloading));
    if (count > 0)
        setStatusMessage(tr("已暂停 %1 个下载任务").arg(count));
    refreshJobs();
}

void DownloadManagerDialog::resumeSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->resumeJobs(selectedIdsWithStatus(
        DownloadJob::Status::Paused));
    if (count > 0)
        setStatusMessage(tr("已继续 %1 个下载任务").arg(count));
    refreshJobs();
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
    refreshJobs();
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
    refreshJobs();
}
