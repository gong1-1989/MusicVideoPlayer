/// @file CacheCenterDialog.cpp
/// @brief 缓存与内容页：只读扫描 media-cache，提供多选清理、校验、置顶与转下载。
#include "ui/CacheCenterDialog.h"

#include "cache/CacheAccess.h"
#include "cache/CacheIoService.h"
#include "ui/DownloadController.h"
#include "ui/ThemeManager.h"
#include "util/ByteFormat.h"
#include "util/Logging.h"

#include <QAction>
#include <QColor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelection>
#include <QItemSelectionModel>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QShowEvent>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace {
constexpr int kColumnPin = 0;
constexpr int kColumnName = 1;
constexpr int kColumnType = 2;
constexpr int kColumnStatus = 3;
constexpr int kColumnSize = 4;
constexpr int kColumnUpdated = 5;
constexpr int kColumnPath = 6;

QTableWidgetItem *readOnlyItem(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    return item;
}
} // namespace

CacheCenterWidget::CacheCenterWidget(DownloadController *downloads, QWidget *parent)
    : QWidget(parent), m_downloads(downloads)
{
    // 作为“下载与缓存”窗口内的页签存在，不再单独设置窗口标题和主题边框；
    // 外层窗口已负责非客户区主题，这里只保留内容区。
    setObjectName(QStringLiteral("CacheCenterWidget"));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);

    m_summary = new QLabel(this);
    m_summary->setWordWrap(true);
    layout->addWidget(m_summary);

    m_table = new QTableWidget(this);
    m_table->setColumnCount(7);
    m_table->setHorizontalHeaderLabels(
        {tr("保留"), tr("名称"), tr("类型"), tr("状态"), tr("大小"), tr("最后使用"),
         tr("缓存路径")});
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(true);
    m_table->setShowGrid(false);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(kColumnName, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(kColumnPath, QHeaderView::Stretch);
    m_table->setColumnWidth(kColumnPin, 44);
    m_table->setColumnWidth(kColumnSize, 92);
    m_table->setColumnWidth(kColumnUpdated, 150);
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_table, 1);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_export = new QPushButton(tr("转为下载"), this);
    m_pin = new QPushButton(tr("保留选中"), this);
    m_merge = new QPushButton(tr("合并重复"), this);
    m_remove = new QPushButton(tr("删除选中"), this);

    buttons->addWidget(m_export);
    buttons->addWidget(m_pin);
    buttons->addWidget(m_merge);
    buttons->addWidget(m_remove);
    buttons->addStretch(1);
    layout->addLayout(buttons);

    auto *hint = new QLabel(
        tr("支持 Ctrl/Shift 多选。正在播放或正在缓存写入的条目会拒绝删除；标记为“保留”的条目在清理时优先保留。"
           "只有完整缓存可以转为下载。右键条目可校验、打开目录或删除。"),
        this);
    hint->setWordWrap(true);
    hint->setEnabled(false);
    layout->addWidget(hint);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    connect(m_export, &QPushButton::clicked, this, &CacheCenterWidget::exportSelected);
    connect(m_pin, &QPushButton::clicked, this, &CacheCenterWidget::togglePinSelected);
    connect(m_merge, &QPushButton::clicked, this, &CacheCenterWidget::mergeDuplicates);
    connect(m_remove, &QPushButton::clicked, this, &CacheCenterWidget::removeSelected);
    connect(m_table, &QTableWidget::itemSelectionChanged, this,
            &CacheCenterWidget::updateButtons);
    connect(m_table, &QTableWidget::customContextMenuRequested, this,
            &CacheCenterWidget::showContextMenu);

    // 目录体积统一由后台线程统计后回填；信号跨线程到达，界面只负责重排。
    connect(CacheIoService::instance(), &CacheIoService::directorySizesReady, this,
            &CacheCenterWidget::applyDirectorySizes);
    // 合并重复副本的删除也在后台：一次可能删掉多个大目录，不能卡住界面。
    connect(CacheIoService::instance(), &CacheIoService::removalFinished, this,
            &CacheCenterWidget::onCacheRemovalFinished);

    refresh();
}

/// @brief 缓存条目右键菜单：把原来的“更多”菜单项按上下文拆开。
/// @note 右键未选中行时先切换选择；空白处右键清空选择，只保留刷新/全量校验/
///       打开缓存目录，避免误删上一次选中的条目。
void CacheCenterWidget::showContextMenu(const QPoint &pos)
{
    if (m_table->selectionModel() == nullptr)
        return;

    const QModelIndex clicked = m_table->indexAt(pos);
    if (!clicked.isValid()) {
        m_table->clearSelection();
    } else if (!m_table->selectionModel()->isRowSelected(clicked.row(), QModelIndex())) {
        m_table->clearSelection();
        m_table->selectRow(clicked.row());
    }

    const QVector<int> rows = selectedRows();
    bool anyComplete = false;
    for (int row : rows)
        anyComplete = anyComplete || m_entries.at(row).complete;

    QMenu menu(this);
    QAction *exportAction = menu.addAction(tr("转为下载"));
    exportAction->setEnabled(anyComplete);
    QAction *pinAction = menu.addAction(rows.isEmpty()
                                            ? tr("保留选中")
                                            : (allSelectedPinned() ? tr("取消保留")
                                                                   : tr("保留选中")));
    pinAction->setEnabled(!rows.isEmpty());
    QAction *verifyAction = menu.addAction(rows.isEmpty() ? tr("完整性校验（全部）")
                                                          : tr("完整性校验"));
    verifyAction->setEnabled(!m_entries.isEmpty());
    menu.addSeparator();
    QAction *mergeAction = menu.addAction(tr("合并重复缓存"));
    mergeAction->setEnabled(!m_entries.isEmpty());
    menu.addSeparator();
    QAction *deleteAction = menu.addAction(tr("删除缓存"));
    deleteAction->setEnabled(!rows.isEmpty());
    menu.addSeparator();
    QAction *openDirAction = menu.addAction(tr("打开缓存目录"));
    QAction *refreshAction = menu.addAction(tr("刷新"));

    QAction *chosen = menu.exec(m_table->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;
    if (chosen == exportAction) {
        exportSelected();
    } else if (chosen == pinAction) {
        togglePinSelected();
    } else if (chosen == verifyAction) {
        verifySelected();
    } else if (chosen == mergeAction) {
        mergeDuplicates();
    } else if (chosen == deleteAction) {
        removeSelected();
    } else if (chosen == refreshAction) {
        refresh();
    } else if (chosen == openDirAction) {
        const QString root = CacheAccess::rootDir();
        if (!QDir().mkpath(root)) {
            setStatus(tr("无法创建缓存目录：%1")
                          .arg(QDir::toNativeSeparators(root)), true);
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(root));
    }
}

void CacheCenterWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    refresh();
}

/// @brief 重新扫描缓存并保留当前选中路径，避免刷新后选择跳走。
/// @note 只在这里清掉体积缓存：用户主动刷新时目录可能已变化（新分片、删集），
///       必须重新统计；后台体积回填走 rebuildRows()，不会再触发新一轮扫描。
void CacheCenterWidget::refresh()
{
    m_directorySizes.clear();
    rebuildRows();
}

/// @brief 用当前快照重建表格；影视目录体积缺失时同步请求后台补算。
/// @note 枚举阶段只读旁车元数据、不做递归 stat：分片目录上千个文件时，
///       递归统计是打开缓存中心的主要卡顿来源。
void CacheCenterWidget::rebuildRows()
{
    QStringList selectedPaths;
    for (int row : selectedRows())
        selectedPaths.append(m_entries.at(row).bodyPath);

    m_entries = CacheAccess::listEntries(false);
    QStringList sizePending;
    for (int row = 0; row < m_entries.size(); ++row) {
        CacheEntry &entry = m_entries[row];
        if (entry.type != MediaType::Video)
            continue;
        const QString directory = QFileInfo(entry.bodyPath).absolutePath();
        const auto it = m_directorySizes.constFind(directory);
        if (it != m_directorySizes.constEnd())
            entry.bytes = it.value();
        else
            sizePending.append(directory);
    }
    m_table->setRowCount(m_entries.size());

    qint64 totalBytes = 0;
    int complete = 0;
    int partial = 0;
    int damaged = 0;
    int pinned = 0;
    int active = 0;
    QVector<int> selectedRowsToRestore;
    for (int row = 0; row < m_entries.size(); ++row) {
        const CacheEntry &entry = m_entries.at(row);
        totalBytes += entry.bytes;
        complete += entry.complete ? 1 : 0;
        partial += (!entry.complete && !entry.damaged) ? 1 : 0;
        damaged += entry.damaged ? 1 : 0;
        pinned += entry.pinned ? 1 : 0;
        active += entry.active ? 1 : 0;

        auto *pin = readOnlyItem(entry.pinned ? QStringLiteral("★") : QString());
        pin->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, kColumnPin, pin);

        auto *name = readOnlyItem(entry.displayName.isEmpty() ? tr("未命名")
                                                              : entry.displayName);
        name->setToolTip(tr("标题：%1\n路径：%2")
                             .arg(entry.displayName,
                                  QDir::toNativeSeparators(entry.bodyPath)));
        m_table->setItem(row, kColumnName, name);

        m_table->setItem(row, kColumnType,
                         readOnlyItem(entry.type == MediaType::Video ? tr("影视")
                                                                     : tr("音乐")));
        auto *status = readOnlyItem(statusText(entry));
        if (entry.damaged) {
            status->setForeground(ThemeManager::instance().semanticError());
        } else if (!entry.complete) {
            status->setForeground(ThemeManager::instance().semanticWarning());
        }
        m_table->setItem(row, kColumnStatus, status);
        m_table->setItem(row, kColumnSize, readOnlyItem(formatBytes(entry.bytes)));
        m_table->setItem(row, kColumnUpdated, readOnlyItem(formatTime(entry.updatedAtMs)));
        auto *path = readOnlyItem(QDir::toNativeSeparators(entry.bodyPath));
        path->setToolTip(QDir::toNativeSeparators(entry.bodyPath));
        m_table->setItem(row, kColumnPath, path);

        if (selectedPaths.contains(entry.bodyPath))
            selectedRowsToRestore.append(row);
    }

    if (!selectedRowsToRestore.isEmpty()) {
        QItemSelection selection;
        for (int row : selectedRowsToRestore) {
            selection.select(m_table->model()->index(row, 0),
                             m_table->model()->index(row, kColumnPath));
        }
        m_table->selectionModel()->select(selection,
                                          QItemSelectionModel::ClearAndSelect
                                              | QItemSelectionModel::Rows);
    }

    const int ignored = CacheAccess::ignoredDirectoryCount();
    QString summary = tr("共 %1 个条目，占用 %2；完整 %3，未完成 %4，异常 %5，保留 %6，播放中 %7。")
                          .arg(m_entries.size())
                          .arg(formatBytes(totalBytes))
                          .arg(complete)
                          .arg(partial)
                          .arg(damaged)
                          .arg(pinned)
                          .arg(active);
    if (!sizePending.isEmpty())
        summary += tr(" 影视目录占用正在后台统计，稍后自动刷新。");
    if (ignored > 0)
        summary += tr(" 另有 %1 个目录不是可识别缓存，未计入。").arg(ignored);
    m_summary->setText(summary);
    MVP_LOG_DEBUG(lcApp) << "缓存中心刷新" << m_entries.size() << totalBytes;
    if (m_entries.isEmpty())
        setStatus(tr("缓存目录为空：%1").arg(QDir::toNativeSeparators(CacheAccess::rootDir())));

    if (!sizePending.isEmpty())
        CacheIoService::instance()->scanDirectorySizes(sizePending);

    updateButtons();
    emit entriesChanged(m_entries.size());
}

/// @brief 后台统计回来的影视目录体积；合并进缓存后重排表格。
/// @note 同一批可能分多次到达（例如两次刷新各请求了一批）；后到的不覆盖先到，
///       但同一目录以最新结果为准，避免陈旧体积固化成死值。
void CacheCenterWidget::applyDirectorySizes(const QHash<QString, qint64> &sizes)
{
    if (sizes.isEmpty() || !isVisible())
        return;
    for (auto it = sizes.cbegin(); it != sizes.cend(); ++it)
        m_directorySizes.insert(it.key(), it.value());
    rebuildRows();
}

QVector<int> CacheCenterWidget::selectedRows() const
{
    QVector<int> rows;
    if (m_table->selectionModel() == nullptr)
        return rows;
    const QModelIndexList selection = m_table->selectionModel()->selectedRows();
    rows.reserve(selection.size());
    for (const QModelIndex &index : selection) {
        if (index.row() >= 0 && index.row() < m_entries.size())
            rows.append(index.row());
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

bool CacheCenterWidget::allSelectedPinned() const
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty())
        return false;
    for (int row : rows) {
        if (!m_entries.at(row).pinned)
            return false;
    }
    return true;
}

void CacheCenterWidget::updateButtons()
{
    const QVector<int> rows = selectedRows();
    bool anyComplete = false;
    for (int row : rows)
        anyComplete = anyComplete || m_entries.at(row).complete;
    m_export->setEnabled(anyComplete);
    m_remove->setEnabled(!rows.isEmpty());
    m_pin->setEnabled(!rows.isEmpty());
    m_merge->setEnabled(!m_entries.isEmpty());
    m_pin->setText(allSelectedPinned() ? tr("取消保留") : tr("保留选中"));
}

/// @brief 选中行（无选中时校验全部）：只比较正文实际大小与旁车记录总长。
/// @note 不计算内容哈希：完整缓存是播放器正在读的媒体文件，整段哈希会造成
///       明显 I/O 抖动；大小和元数据一致性已能识别截断/半成品/缺正文。
void CacheCenterWidget::verifySelected()
{
    QVector<int> rows = selectedRows();
    const bool all = rows.isEmpty();
    if (all) {
        rows.resize(m_entries.size());
        for (int i = 0; i < m_entries.size(); ++i)
            rows[i] = i;
    }
    if (rows.isEmpty()) {
        setStatus(tr("没有可校验的缓存。"));
        return;
    }

    int okCount = 0;
    int partialCount = 0;
    int damagedCount = 0;
    int missingCount = 0;
    QStringList damagedNames;
    for (int row : rows) {
        const CacheEntry &entry = m_entries.at(row);
        const qint64 actual = QFileInfo(entry.bodyPath).size();
        if (actual <= 0) {
            ++missingCount;
            damagedNames.append(entry.displayName);
        } else if (entry.totalBytes > 0 && actual != entry.totalBytes) {
            ++damagedCount;
            damagedNames.append(entry.displayName);
        } else if (entry.complete) {
            ++okCount;
        } else {
            ++partialCount;
        }
    }

    QString message = tr("校验完成：完整 %1，未完成 %2，异常 %3，缺正文 %4。")
                          .arg(okCount)
                          .arg(partialCount)
                          .arg(damagedCount)
                          .arg(missingCount);
    if (!damagedNames.isEmpty()) {
        message += tr(" 异常条目：%1")
                       .arg(damagedNames.mid(0, 5).join(QStringLiteral("、"))
                            + (damagedNames.size() > 5 ? tr(" 等") : QString()));
    }
    setStatus(message, damagedCount + missingCount > 0);
}

/// @brief 保留/取消保留合并为一个按钮：全选已保留时执行取消。
void CacheCenterWidget::togglePinSelected()
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty()) {
        setStatus(tr("请先选择要保留的条目。"), true);
        return;
    }
    const bool pin = !allSelectedPinned();
    int changed = 0;
    int failed = 0;
    for (int row : rows) {
        if (CacheAccess::setPinned(m_entries.at(row).bodyPath, pin))
            ++changed;
        else
            ++failed;
    }
    refresh();
    setStatus((pin ? tr("已保留 %1 个条目") : tr("已取消保留 %1 个条目")).arg(changed)
                  + (failed > 0 ? tr("，%1 个写入失败").arg(failed) : QString()),
              failed > 0);
    MVP_LOG_INFO(lcApp) << "缓存中心保留条目" << pin << changed << failed;
}

void CacheCenterWidget::exportSelected()
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty()) {
        setStatus(tr("请先选择要转为下载的完整缓存。"), true);
        return;
    }
    if (m_downloads == nullptr) {
        setStatus(tr("下载服务不可用，无法转为下载。"), true);
        return;
    }
    int okCount = 0;
    QStringList errors;
    for (int row : rows) {
        const CacheEntry &entry = m_entries.at(row);
        QString error;
        if (m_downloads->exportCacheEntry(entry, &error))
            ++okCount;
        else
            errors.append(tr("%1：%2").arg(entry.displayName, error));
    }
    if (!errors.isEmpty()) {
        QMessageBox::warning(this, tr("缓存转下载"),
                             tr("成功 %1 个，失败 %2 个。\n\n%3")
                                 .arg(okCount)
                                 .arg(errors.size())
                                 .arg(errors.mid(0, 10).join(QStringLiteral("\n"))));
    }
    refresh();
    setStatus(tr("已转为下载 %1 个，失败 %2 个。").arg(okCount).arg(errors.size()),
              !errors.isEmpty());
    MVP_LOG_INFO(lcApp) << "缓存中心转下载" << okCount << errors.size();
}

void CacheCenterWidget::removeSelected()
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty()) {
        setStatus(tr("请先选择要删除的缓存。"), true);
        return;
    }
    qint64 bytes = 0;
    int active = 0;
    for (int row : rows) {
        bytes += m_entries.at(row).bytes;
        active += m_entries.at(row).active ? 1 : 0;
    }
    const QMessageBox::StandardButton answer = QMessageBox::question(
        this, tr("删除缓存"),
        tr("将删除 %1 个缓存条目，共 %2。\n"
           "%3\n\n删除后再次播放需要重新缓存。确定继续？")
            .arg(rows.size())
            .arg(formatBytes(bytes))
            .arg(active > 0 ? tr("其中 %1 个正在播放，删除会被拒绝并保留。").arg(active)
                            : tr("已标记保留的条目也会一并删除。")),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    QStringList paths;
    QStringList names;
    for (int row : rows) {
        paths.append(m_entries.at(row).bodyPath);
        names.append(m_entries.at(row).displayName);
    }

    int removed = 0;
    int activeFailed = 0;
    QStringList failed;
    for (int i = 0; i < paths.size(); ++i) {
        // 用户在缓存中心手动删选中条目：这是明确意图，忽略“保留”标记；
        // 正在播放或正被缓存的条目仍由缓存层拒绝，不会被这里删掉。
        if (CacheAccess::removePathNow(paths.at(i), true)) {
            ++removed;
        } else if ((i < m_entries.size() && m_entries.at(rows.at(i)).active)
                   || CacheAccess::isPathBusy(paths.at(i))) {
            // 播放中的拒绝和“构建器正在写”的拒绝对用户是同一件事，合并计数，
            // 否则正在下载的那条会被报成“删除失败”，看着像程序出错。
            ++activeFailed;
        } else {
            failed.append(names.at(i));
        }
    }
    refresh();
    QString message = tr("已删除 %1 个").arg(removed);
    if (activeFailed > 0)
        message += tr("；%1 个正在播放或缓存写入中，未删除").arg(activeFailed);
    if (!failed.isEmpty())
        message += tr("；%1 个删除失败：%2")
                       .arg(failed.size())
                       .arg(failed.mid(0, 5).join(QStringLiteral("、")));
    setStatus(message, activeFailed + failed.size() > 0);
    MVP_LOG_INFO(lcApp) << "缓存中心删除条目" << removed << activeFailed
                        << failed.size();
}

/// @brief 合并同剧同集的重复缓存目录，只保留一份。
/// @note 先规划、再确认、最后逐条删除；正在播放的分组不会被规划进来。
void CacheCenterWidget::mergeDuplicates()
{
    const QVector<QString> paths = CacheAccess::duplicatePathsToRemove();
    if (paths.isEmpty()) {
        setStatus(tr("没有发现可合并的重复缓存。"));
        return;
    }

    qint64 bytes = 0;
    for (const CacheEntry &entry : m_entries) {
        if (paths.contains(entry.bodyPath))
            bytes += entry.bytes;
    }
    const QMessageBox::StandardButton answer = QMessageBox::question(
        this, tr("合并重复缓存"),
        tr("发现 %1 个重复副本，共 %2。\n"
           "每个同剧同集只保留完整优先、体积更大或更新时间更近的一份，"
           "其余副本会被删除。\n\n合并后缓存页条目数和目录数会对齐，"
           "但被删除的副本缓存需要重新下载。确定继续？")
            .arg(paths.size())
            .arg(formatBytes(bytes)),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    if (m_mergePending) {
        setStatus(tr("上一次合并仍在后台进行，请稍候。"));
        return;
    }
    // 一次可能删掉多个整集分片目录，同步删会让窗口在确认后冻住几秒到几十秒；
    // 交给后台线程逐条重试，完成后回到 onCacheRemovalFinished 刷新列表。
    m_mergePending = true;
    CacheIoService::instance()->removePaths(QStringLiteral("cache-center-merge"), paths,
                                            10, 500);
    setStatus(tr("正在后台删除 %1 个重复副本（共 %2）……")
                  .arg(paths.size())
                  .arg(formatBytes(bytes)));
    MVP_LOG_INFO(lcApp) << "缓存中心合并重复：已投递后台删除" << paths.size();
}

/// @brief 后台删除重复副本的回报；成功后刷新列表，失败保留提示。
void CacheCenterWidget::onCacheRemovalFinished(const QString &requestId, bool ok,
                                               const QString &detail)
{
    // 后台服务是进程级单例，下载队列与播放列表的删除请求也会到这里，
    // 只处理自己投递的那一类。
    if (requestId != QLatin1String("cache-center-merge"))
        return;
    m_mergePending = false;
    refresh();
    if (ok) {
        setStatus(tr("已合并删除重复副本，列表已刷新。"));
        MVP_LOG_INFO(lcApp) << "缓存中心合并重复完成";
    } else {
        setStatus(tr("部分重复副本未删除（可能在播放或被占用）：%1").arg(detail), true);
        MVP_LOG_WARNING(lcApp) << "缓存中心合并重复未完全成功：" << detail;
    }
}

void CacheCenterWidget::setStatus(const QString &text, bool warning)
{
    m_status->setText(text);
    m_status->setStyleSheet(
        warning ? QStringLiteral("color:%1;")
                      .arg(ThemeManager::instance().semanticError().name())
                : QString());
}

QString CacheCenterWidget::statusText(const CacheEntry &entry)
{
    QString status;
    if (entry.active)
        status = tr("播放中");
    if (entry.damaged)
        status = status.isEmpty() ? tr("异常") : status + tr(" · 异常");
    else if (entry.complete)
        status = status.isEmpty() ? tr("完整") : status + tr(" · 完整");
    else
        status = status.isEmpty() ? tr("未完成") : status + tr(" · 未完成");
    if (entry.metadataMissing && !entry.damaged)
        status += tr(" · 元数据缺失");
    return status;
}

/// @brief 表格里的体积文字；统一走 ByteFormat，避免与更新页口径不一致。
QString CacheCenterWidget::formatBytes(qint64 bytes)
{
    return ByteFormat::formatBytes(bytes);
}

QString CacheCenterWidget::formatTime(qint64 ms)
{
    if (ms <= 0)
        return QStringLiteral("-");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}
