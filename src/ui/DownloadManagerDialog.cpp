/// @file DownloadManagerDialog.cpp
/// @brief “下载与缓存”窗口的数据绑定、三页签、批量操作与队列拖拽实现。
#include "ui/DownloadManagerDialog.h"
#include "ui_DownloadManagerDialog.h"

#include "download/DownloadManager.h"
#include "download/MediaRemux.h"
#include "ui/CacheCenterDialog.h"
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include <QAction>
#include <QAbstractItemView>
#include <QApplication>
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
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>
#include <QVector>

Q_LOGGING_CATEGORY(lcDownloadManagerDialog, "mvp.ui.download")

namespace {

/// 拖拽队列只在本窗口内部使用；不放行默认 InternalMove，避免源行被删。
const char *kJobMime = "application/x-mvp-download-jobs";

/// @brief 把字节数格式化为便于阅读的 KB/MB/GB。
QString humanSize(qint64 bytes)
{
    if (bytes <= 0)
        return QStringLiteral("—");
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    const double kb = double(bytes) / 1024.0;
    if (kb < 1024.0)
        return QStringLiteral("%1 KB").arg(kb, 0, 'f', 1);
    const double mb = kb / 1024.0;
    if (mb < 1024.0)
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
}

/// @brief 生成已完成任务的文件大小文本；文件缺失时显示占位符。
QString completedSizeText(const DownloadJob &job)
{
    const QFileInfo info(job.filePath);
    if (!info.exists() || info.size() <= 0)
        return QStringLiteral("—");
    return humanSize(info.size());
}

/// @brief 生成“已下载 / 总大小”文本；总大小未知时只显示已下载量。
QString sizeText(const DownloadJob &job)
{
    if (job.bytesTotal > 0) {
        QString total = humanSize(job.bytesTotal);
        // HLS 播放列表通常没有逐片字节总长，下载中的总量按已完成分片平均值
        // 估算；用 ≈ 明确它不是服务器给出的精确 Content-Length。
        if (job.hls && job.bytesReceived > 0 && job.bytesReceived < job.bytesTotal)
            total.prepend(QStringLiteral("≈"));
        return QStringLiteral("%1 / %2").arg(humanSize(job.bytesReceived), total);
    }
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

/// @brief 构建“下载与缓存”窗口，并把缓存内容页嵌入第三个页签。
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
    m_completedTree = ui->completedManagerTree;
    configureTree(m_tree, false);
    configureTree(m_completedTree, true);
    // 未完成页支持拖拽排队；已完成页只读，不进入下载队列拖拽逻辑。
    m_tree->setAcceptDrops(true);
    m_tree->viewport()->setAcceptDrops(true);
    m_tree->viewport()->installEventFilter(this);

    m_summary = ui->label_downloadSummary;
    m_completedSummary = ui->label_completedSummary;
    m_statusLabel = ui->label_downloadStatus;
    m_primary = ui->btn_primaryAction;
    m_remove = ui->btn_downloadRemove;
    m_completedOpenFile = ui->btn_completedOpenFile;
    m_completedOpenFolder = ui->btn_completedOpenFolder;
    m_completedRemove = ui->btn_completedRemove;
    m_completedClear = ui->btn_completedClear;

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

    applyHeaderStyle();

    const QString baseHint =
        MediaRemux::isAvailable()
            ? tr("音乐和影视都先下载到应用暂存区，完成后发布到下载目录；HLS 分片会合并后用内置 FFmpeg 无损转成 MP4。")
            : tr("音乐和影视都先下载到应用暂存区，完成后发布到下载目录；HLS 分片会合并成一个 TS 文件（当前未找到 FFmpeg，不转 MP4）。");
    ui->downloadManagerHint->setText(
        baseHint
        + tr("支持 Ctrl/Shift 多选和拖拽排队；下载中可暂停并保留进度，“停止选中”会删除未完成部分。"));

    // 页签三承载原来的“缓存与内容中心”，只共用窗口入口和主题，
    // 不改缓存条目的列和操作语义。
    m_cachePage = new CacheCenterWidget(downloads, this);
    ui->layout_cachePage->addWidget(m_cachePage);
    connect(m_cachePage, &CacheCenterWidget::entriesChanged, this,
            &DownloadManagerDialog::updateTabLabels);

    connect(m_primary, &QPushButton::clicked, this,
            &DownloadManagerDialog::handlePrimaryAction);
    connect(m_remove, &QPushButton::clicked, this,
            &DownloadManagerDialog::removeSelected);
    connect(m_completedOpenFile, &QPushButton::clicked, this,
            &DownloadManagerDialog::openSelectedFile);
    connect(m_completedOpenFolder, &QPushButton::clicked, this,
            &DownloadManagerDialog::openSelectedFolder);
    connect(m_completedRemove, &QPushButton::clicked, this,
            &DownloadManagerDialog::removeSelected);
    connect(m_completedClear, &QPushButton::clicked, this,
            &DownloadManagerDialog::clearCompleted);

    connect(m_tree, &QTreeWidget::itemSelectionChanged, this,
            &DownloadManagerDialog::updateButtons);
    connect(m_completedTree, &QTreeWidget::itemSelectionChanged, this,
            &DownloadManagerDialog::updateCompletedButtons);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this,
            &DownloadManagerDialog::showContextMenu);
    connect(m_completedTree, &QTreeWidget::customContextMenuRequested, this,
            &DownloadManagerDialog::showCompletedContextMenu);
    connect(m_tabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 2 && m_cachePage != nullptr)
            m_cachePage->refresh();
        updateButtons();
        updateCompletedButtons();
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

/// @brief 统一两张任务树的列、选择与拖拽基础设置。
/// @note 未完成页需要状态、进度和实时速度；已完成页只保留名称、文件大小和
///       保存位置，避免把已结束任务的 100% 和 0 B/s 当成有效信息展示。
void DownloadManagerDialog::configureTree(QTreeWidget *tree, bool completedList)
{
    if (tree == nullptr)
        return;
    // 行内不再有分组层级，缩进归零可去掉 Windows 上左侧的 branch 占位区。
    tree->setRootIsDecorated(false);
    tree->setIndentation(0);
    tree->setItemsExpandable(false);
    tree->setExpandsOnDoubleClick(false);
    tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    // 默认 InternalMove 会移动源行并在重建刷新时丢任务；未完成页只允许自绘
    // 拖拽，真正排序交给 DownloadManager::moveJobs()。
    tree->setDragEnabled(false);
    tree->setAcceptDrops(false);
    tree->setContextMenuPolicy(Qt::CustomContextMenu);
    tree->setColumnCount(completedList ? 3 : 6);
    tree->setHeaderLabels(completedList
        ? QStringList{tr("名称"), tr("大小"), tr("保存位置")}
        : QStringList{tr("名称"), tr("状态"), tr("进度"), tr("速度"),
                      tr("大小"), tr("保存位置")});
    if (tree->header() != nullptr) {
        tree->header()->setStretchLastSection(true);
        tree->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        if (completedList) {
            tree->header()->setSectionResizeMode(2, QHeaderView::Stretch);
        } else {
            tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
            tree->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
            tree->header()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
            tree->header()->setSectionResizeMode(5, QHeaderView::Stretch);
        }
    }
}

/// @brief 按当前明暗主题重设两张任务树的表头样式。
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

    auto styleHeader = [&](QTreeWidget *tree) {
        if (tree == nullptr || tree->header() == nullptr)
            return;
        auto *header = tree->header();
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
    };
    styleHeader(m_tree);
    styleHeader(m_completedTree);
}

void DownloadManagerDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    ThemeManager::instance().applyWindowChrome(this);
    if (m_cachePage != nullptr && m_tabs != nullptr && m_tabs->currentIndex() == 2)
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

/// @brief 依据 DownloadManager 的当前任务快照重建未完成页与已完成页。
/// @note 重建前保存两页的选中 id（多选），重建后按 id 恢复；进度刷新不能
///       把用户正在批量操作的选区清掉。任务只出现在其中一页，因此两张树
///       可以共用同一份 id 到行的索引。
void DownloadManagerDialog::rebuild()
{
    if (m_manager == nullptr || m_tree == nullptr || m_completedTree == nullptr)
        return;
    if (m_dragActive)
        return;

    m_selectedIds.clear();
    for (const QString &id : selectedIdsIn(m_tree))
        m_selectedIds.insert(id);
    for (const QString &id : selectedIdsIn(m_completedTree))
        m_selectedIds.insert(id);
    QTreeWidget *currentTree = taskTreeForCurrentPage();
    const QTreeWidgetItem *current = currentTree != nullptr ? currentTree->currentItem()
                                                            : nullptr;
    m_currentId = current != nullptr
        ? current->data(0, Qt::UserRole).toString()
        : QString();

    {
        const QSignalBlocker activeBlocker(m_tree);
        const QSignalBlocker completedBlocker(m_completedTree);
        // 批量构建期间关掉重绘，避免每插一行就触发一次布局和表头
        // ResizeToContents。
        const bool activeUpdates = m_tree->updatesEnabled();
        const bool activeViewport = m_tree->viewport()->updatesEnabled();
        const bool completedUpdates = m_completedTree->updatesEnabled();
        const bool completedViewport = m_completedTree->viewport()->updatesEnabled();
        m_tree->setUpdatesEnabled(false);
        m_tree->viewport()->setUpdatesEnabled(false);
        m_completedTree->setUpdatesEnabled(false);
        m_completedTree->viewport()->setUpdatesEnabled(false);

        m_jobRows.clear();
        m_jobBars.clear();
        m_tree->clear();
        m_completedTree->clear();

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
        m_summary->setText(tr("未完成 %1 个 · 总速度 %2")
                               .arg(active.size())
                               .arg(speedText(totalSpeed)));
        const int pendingCleanup = m_manager->cacheCleanupPendingCount();
        m_completedSummary->setText(
            pendingCleanup > 0
                ? tr("已完成 %1 个 · %2 个正在清理播放缓存")
                      .arg(completed.size())
                      .arg(pendingCleanup)
                : tr("已完成 %1 个 · 可打开文件或移除记录").arg(completed.size()));

        QTreeWidgetItem *currentRow = nullptr;
        auto addJob = [this, &currentRow](QTreeWidget *tree, const DownloadJob &job,
                                          bool withProgress) {
            auto *row = new QTreeWidgetItem(tree);
            row->setData(0, Qt::UserRole, job.id);
            row->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            // 已完成记录的缓存清理是异步的：这里直接反映“清理中”，
            // 用户在列表上就能看到点击移除后的进展。
            const QString name = withProgress ? job.item.title
                                             : completedDisplayName(job);
            row->setText(0, name);
            row->setToolTip(0, name);
            const QString path = QFileInfo(job.filePath).absoluteFilePath();

            if (withProgress) {
                row->setText(1, job.statusText());
                row->setToolTip(1, job.statusText());
                const QString speed = job.status == DownloadJob::Status::Downloading
                    ? speedText(job.bytesPerSecond)
                    : QStringLiteral("—");
                row->setText(3, speed);
                row->setToolTip(3, speed);
                row->setText(4, sizeText(job));
                row->setText(5, path);
                row->setToolTip(5, path);

                auto *bar = new QProgressBar(tree);
                // 进度条只用于展示；让鼠标事件穿透到 viewport，否则按在
                // 进度列无法起拖，也无法用 Ctrl/Shift 在整行任意位置多选。
                bar->setAttribute(Qt::WA_TransparentForMouseEvents, true);
                bar->setRange(0, 100);
                bar->setValue(job.percent());
                bar->setTextVisible(true);
                bar->setFormat(QStringLiteral("%1%").arg(job.percent()));
                bar->setMinimumWidth(150);
                tree->setItemWidget(row, 2, bar);
                m_jobBars.insert(job.id, bar);
            } else {
                // 已完成记录只保留最终文件大小；状态、进度和速度对结束任务
                // 没有继续更新的意义，也不再创建进度条子控件。
                const QString size = completedSizeText(job);
                row->setText(1, size);
                row->setToolTip(1, size);
                row->setText(2, path);
                row->setToolTip(2, path);
            }
            m_jobRows.insert(job.id, row);

            if (m_selectedIds.contains(job.id))
                row->setSelected(true);
            if (job.id == m_currentId)
                currentRow = row;
        };

        for (const DownloadJob &job : active)
            addJob(m_tree, job, true);
        if (active.isEmpty()) {
            auto *empty = new QTreeWidgetItem(m_tree);
            empty->setText(0, tr("暂无未完成的下载"));
            empty->setFlags(Qt::ItemIsEnabled);
            empty->setFirstColumnSpanned(true);
        }

        for (const DownloadJob &job : completed)
            addJob(m_completedTree, job, false);
        if (completed.isEmpty()) {
            auto *empty = new QTreeWidgetItem(m_completedTree);
            empty->setText(0, tr("暂无已完成记录"));
            empty->setFlags(Qt::ItemIsEnabled);
            empty->setFirstColumnSpanned(true);
        }

        if (currentRow != nullptr)
            currentRow->treeWidget()->setCurrentItem(
                currentRow, 0, QItemSelectionModel::NoUpdate);

        m_completedTree->viewport()->setUpdatesEnabled(completedViewport);
        m_completedTree->setUpdatesEnabled(completedUpdates);
        m_tree->viewport()->setUpdatesEnabled(activeViewport);
        m_tree->setUpdatesEnabled(activeUpdates);
    }

    updateButtons();
    updateCompletedButtons();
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
            if (rowIt.value()->treeWidget()
                != (jobCompleted ? m_completedTree : m_tree)) {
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
            // 已完成记录只可能因为“缓存清理中”这一件事变化：清理开始时加后缀，
            // 清理成功、记录被移除时整表会重建。这里只更新名称，避免每轮刷新
            // 都去碰大小与路径列。
            QTreeWidgetItem *row = m_jobRows.value(job.id, nullptr);
            if (row != nullptr) {
                const QString name = completedDisplayName(job);
                if (row->text(0) != name) {
                    row->setText(0, name);
                    row->setToolTip(0, name);
                }
            }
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

    m_summary->setText(tr("未完成 %1 个 · 总速度 %2")
                           .arg(activeCount)
                           .arg(speedText(totalSpeed)));
    const int pendingCleanup = m_manager->cacheCleanupPendingCount();
    m_completedSummary->setText(
        pendingCleanup > 0
            ? tr("已完成 %1 个 · %2 个正在清理播放缓存")
                  .arg(completedCount)
                  .arg(pendingCleanup)
            : tr("已完成 %1 个 · 可打开文件或移除记录").arg(completedCount));

    // 只有状态变化才会影响按钮可用性和页签里的未完成计数；纯进度/速度
    // 变化不碰这两个函数，避免它们再遍历一次全部任务。
    if (statusChanged) {
        updateButtons();
        updateCompletedButtons();
        updateTabLabels();
    }
}

/// @brief 未完成页按钮：只处理下载中、排队、暂停和失败任务。
void DownloadManagerDialog::updateButtons()
{
    const QStringList ids = selectedIdsIn(m_tree);
    bool anyDownloading = false;
    bool anyQueued = false;
    bool anyUserPaused = false;
    bool anyFailed = false;
    for (const QString &id : ids) {
        const DownloadJob *job = jobById(id);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyQueued = anyQueued
            || (job->status == DownloadJob::Status::Paused && !job->pausedByUser);
        anyUserPaused = anyUserPaused
            || (job->status == DownloadJob::Status::Paused && job->pausedByUser);
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
    }

    m_remove->setEnabled(!ids.isEmpty());
    m_remove->setText(tr("停止选中"));

    // 主按钮只呈现当前选区最可能执行的一个动作；其余批量操作仍在右键菜单。
    // 优先级按“活动任务 → 可继续任务 → 失败任务”排序：全选未完成任务时
    // 即使夹着失败项，也要先给出“暂停选中”，否则排队任务无法一键冻结。
    m_primaryAction = PrimaryAction::None;
    m_primary->setEnabled(false);
    m_primary->setText(tr("选择任务"));
    if (anyDownloading || anyQueued) {
        // 排队任务与下载中任务都算“可暂停”：暂停排队任务会立即冻结它，
        // 避免并发槽位空出后自动开始。
        m_primaryAction = PrimaryAction::Pause;
        m_primary->setText(ids.size() > 1 ? tr("暂停选中") : tr("暂停下载"));
        m_primary->setEnabled(true);
    } else if (anyUserPaused) {
        m_primaryAction = PrimaryAction::Resume;
        m_primary->setText(tr("继续选中"));
        m_primary->setEnabled(true);
    } else if (anyFailed) {
        m_primaryAction = PrimaryAction::RetryFailed;
        m_primary->setText(tr("重试失败"));
        m_primary->setEnabled(true);
    }
}

/// @brief 已完成页按钮：只启用打开文件、打开目录、移除记录和清空已完成。
void DownloadManagerDialog::updateCompletedButtons()
{
    const QStringList ids = selectedIdsIn(m_completedTree);
    const DownloadJob *single = ids.size() == 1 ? jobById(ids.first()) : nullptr;
    const bool fileExists = single != nullptr
        && single->status == DownloadJob::Status::Completed
        && QFileInfo::exists(single->filePath);

    if (m_completedOpenFile != nullptr)
        m_completedOpenFile->setEnabled(fileExists);
    if (m_completedOpenFolder != nullptr)
        m_completedOpenFolder->setEnabled(single != nullptr
                                          && !single->filePath.isEmpty());
    if (m_completedRemove != nullptr) {
        // 全部选中项都在清理缓存时不能再来一次：记录要等后台回报后才会消失，
        // 重复点击只会重复提示“正在后台清理”。
        const int pending = pendingCleanupCount(ids);
        m_completedRemove->setEnabled(!ids.isEmpty() && pending < ids.size());
        m_completedRemove->setToolTip(
            pending > 0 ? tr("播放缓存正在后台清理，完成后记录会自动移除") : QString());
    }

    bool hasCompleted = false;
    if (m_manager != nullptr) {
        for (const DownloadJob &job : m_manager->jobs()) {
            if (job.status == DownloadJob::Status::Completed) {
                hasCompleted = true;
                break;
            }
        }
    }
    if (m_completedClear != nullptr)
        m_completedClear->setEnabled(hasCompleted);
}

/// @brief 已完成记录的名称；后台清理缓存期间追加“清理中”。
/// @note 这条记录此时既不能打开文件也不该被再次移除，名称上直接说明状态，
///       比只给状态栏一行文案更容易被注意到。
QString DownloadManagerDialog::completedDisplayName(const DownloadJob &job) const
{
    if (m_manager != nullptr && m_manager->isCacheCleanupPending(job.id))
        return tr("%1（清理中…）").arg(job.item.title);
    return job.item.title;
}

/// @brief 选中集合里正在后台清理缓存的任务数。
int DownloadManagerDialog::pendingCleanupCount(const QStringList &ids) const
{
    if (m_manager == nullptr)
        return 0;
    int pending = 0;
    for (const QString &id : ids) {
        if (m_manager->isCacheCleanupPending(id))
            ++pending;
    }
    return pending;
}

/// @brief 更新两个页签上的实时计数。
void DownloadManagerDialog::updateTabLabels()
{
    if (m_tabs == nullptr)
        return;
    int unfinished = 0;
    int completed = 0;
    if (m_manager != nullptr) {
        for (const DownloadJob &job : m_manager->jobs()) {
            if (job.status == DownloadJob::Status::Completed)
                ++completed;
            else
                ++unfinished;
        }
    }
    m_tabs->setTabText(0, tr("未完成 (%1)").arg(unfinished));
    m_tabs->setTabText(1, tr("已完成 (%1)").arg(completed));
    const int cacheEntries = m_cachePage != nullptr ? m_cachePage->entryCount() : 0;
    m_tabs->setTabText(2, tr("缓存内容 (%1)").arg(cacheEntries));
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
    case PrimaryAction::None:
        break;
    }
}

/// @brief 当前任务页对应的任务树；缓存页没有选中任务，默认回未完成页。
QTreeWidget *DownloadManagerDialog::taskTreeForCurrentPage() const
{
    return (m_tabs != nullptr && m_tabs->currentIndex() == 1) ? m_completedTree
                                                               : m_tree;
}

QStringList DownloadManagerDialog::selectedIdsIn(const QTreeWidget *tree) const
{
    QStringList ids;
    if (tree == nullptr)
        return ids;
    const QList<QTreeWidgetItem *> items = tree->selectedItems();
    for (const QTreeWidgetItem *item : items) {
        const QString id = item->data(0, Qt::UserRole).toString();
        if (!id.isEmpty() && !ids.contains(id))
            ids.append(id);
    }
    return ids;
}

QStringList DownloadManagerDialog::selectedIds() const
{
    return selectedIdsIn(taskTreeForCurrentPage());
}

/// @brief 只收集用户主动暂停的任务；“等待下载”的排队任务不算可继续项。
QStringList DownloadManagerDialog::selectedUserPausedIds() const
{
    QStringList ids;
    for (const QString &id : selectedIdsIn(m_tree)) {
        const DownloadJob *job = jobById(id);
        if (job != nullptr && job->status == DownloadJob::Status::Paused
            && job->pausedByUser) {
            ids.append(id);
        }
    }
    return ids;
}

QStringList DownloadManagerDialog::selectedIdsWithStatus(DownloadJob::Status status) const
{
    QStringList ids;
    for (const QString &id : selectedIdsIn(m_tree)) {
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
    QTreeWidget *tree = taskTreeForCurrentPage();
    const QTreeWidgetItem *item = tree != nullptr ? tree->currentItem() : nullptr;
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
    QString beforeId;
    if (item != nullptr) {
        const QString id = item->data(0, Qt::UserRole).toString();
        if (id.isEmpty()) {
            // 落在空状态占位行上：按“放到末尾”处理。
            beforeId.clear();
        } else {
            const QRect rect = m_tree->visualItemRect(item);
            if (pos.y() > rect.center().y()) {
                const int next = m_tree->indexOfTopLevelItem(item) + 1;
                if (next < m_tree->topLevelItemCount())
                    beforeId = m_tree->topLevelItem(next)->data(0, Qt::UserRole).toString();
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

/// @brief 未完成页右键菜单：只提供暂停/继续/重试/停止，不出现完成记录操作。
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

    const QStringList ids = selectedIdsIn(m_tree);
    if (ids.isEmpty())
        return;

    bool anyDownloading = false;
    bool anyQueued = false;
    bool anyUserPaused = false;
    bool anyFailed = false;
    for (const QString &selectedId : ids) {
        const DownloadJob *job = jobById(selectedId);
        if (job == nullptr)
            continue;
        anyDownloading = anyDownloading || job->status == DownloadJob::Status::Downloading;
        anyQueued = anyQueued
            || (job->status == DownloadJob::Status::Paused && !job->pausedByUser);
        anyUserPaused = anyUserPaused
            || (job->status == DownloadJob::Status::Paused && job->pausedByUser);
        anyFailed = anyFailed || job->status == DownloadJob::Status::Failed;
    }

    QMenu menu(this);
    if (anyDownloading || anyQueued) {
        connect(menu.addAction(tr("暂停选中")), &QAction::triggered, this,
                &DownloadManagerDialog::pauseSelected);
    }
    if (anyUserPaused) {
        connect(menu.addAction(tr("继续选中")), &QAction::triggered, this,
                &DownloadManagerDialog::resumeSelected);
    }
    if (anyFailed) {
        connect(menu.addAction(tr("重试失败")), &QAction::triggered, this,
                &DownloadManagerDialog::retrySelected);
    }
    if (!menu.actions().isEmpty())
        menu.addSeparator();
    connect(menu.addAction(tr("停止选中")), &QAction::triggered, this,
            &DownloadManagerDialog::removeSelected);

    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

/// @brief 已完成页右键菜单：只提供打开文件/目录、移除记录和清空已完成。
void DownloadManagerDialog::showCompletedContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = m_completedTree->itemAt(pos);
    const QString id = item != nullptr ? item->data(0, Qt::UserRole).toString() : QString();
    if (!id.isEmpty() && !item->isSelected()) {
        {
            const QSignalBlocker blocker(m_completedTree);
            m_completedTree->clearSelection();
            item->setSelected(true);
            m_completedTree->setCurrentItem(item);
        }
        updateCompletedButtons();
    }

    const QStringList ids = selectedIdsIn(m_completedTree);
    const DownloadJob *single = ids.size() == 1 ? jobById(ids.first()) : nullptr;
    bool hasCompleted = false;
    if (m_manager != nullptr) {
        for (const DownloadJob &job : m_manager->jobs()) {
            if (job.status == DownloadJob::Status::Completed) {
                hasCompleted = true;
                break;
            }
        }
    }
    if (ids.isEmpty() && !hasCompleted)
        return;

    QMenu menu(this);
    if (single != nullptr && single->status == DownloadJob::Status::Completed) {
        auto *openFile = menu.addAction(tr("打开文件"));
        openFile->setEnabled(QFileInfo::exists(single->filePath));
        connect(openFile, &QAction::triggered, this,
                &DownloadManagerDialog::openSelectedFile);
        auto *openFolder = menu.addAction(tr("打开目录"));
        openFolder->setEnabled(!single->filePath.isEmpty());
        connect(openFolder, &QAction::triggered, this,
                &DownloadManagerDialog::openSelectedFolder);
    }
    if (!ids.isEmpty()) {
        if (!menu.actions().isEmpty())
            menu.addSeparator();
        const int pending = pendingCleanupCount(ids);
        auto *remove = menu.addAction(pending >= ids.size() && !ids.isEmpty()
                                          ? tr("移除记录（清理中…）")
                                          : tr("移除记录"));
        remove->setEnabled(pending < ids.size());
        if (pending > 0)
            remove->setToolTip(tr("播放缓存正在后台清理，完成后记录会自动移除"));
        connect(remove, &QAction::triggered, this, &DownloadManagerDialog::removeSelected);
    }
    if (hasCompleted) {
        if (!menu.actions().isEmpty())
            menu.addSeparator();
        connect(menu.addAction(tr("清空已完成")), &QAction::triggered, this,
                &DownloadManagerDialog::clearCompleted);
    }

    if (!menu.actions().isEmpty())
        menu.exec(m_completedTree->viewport()->mapToGlobal(pos));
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
    // 不再只筛 Downloading：排队中的任务也必须冻结，否则并发槽位一空出
    // 就会自动开始，和用户点击“暂停选中”的意图相反。
    const int count = m_manager->pauseJobs(selectedIdsIn(m_tree));
    if (count > 0)
        setStatusMessage(tr("已暂停 %1 个下载任务").arg(count));
    refreshJobs();
}

void DownloadManagerDialog::resumeSelected()
{
    if (m_manager == nullptr)
        return;
    const int count = m_manager->resumeJobs(selectedUserPausedIds());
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
