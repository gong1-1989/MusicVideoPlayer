/// @file CacheCenterDialog.cpp
/// @brief 缓存与内容中心：只读扫描 media-cache，提供多选清理、校验、置顶与转下载。
#include "ui/CacheCenterDialog.h"

#include "ui/DownloadController.h"
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include <QColor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelection>
#include <QItemSelectionModel>
#include <QLabel>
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

CacheCenterDialog::CacheCenterDialog(DownloadController *downloads, QWidget *parent)
    : QDialog(parent), m_downloads(downloads)
{
    setObjectName(QStringLiteral("CacheCenterDialog"));
    setWindowTitle(tr("缓存与内容中心"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    // 独立窗口不会随主窗口自动获得深色标题栏；显式应用后
    // 非客户区与暗色内容面板一致，避免顶部出现一条白边。
    ThemeManager::instance().applyWindowChrome(this);
    resize(980, 560);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(10);

    auto *title = new QLabel(tr("缓存与内容中心"), this);
    QFont titleFont = title->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 2);
    title->setFont(titleFont);
    layout->addWidget(title);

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
    layout->addWidget(m_table, 1);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_refresh = new QPushButton(tr("刷新"), this);
    m_verify = new QPushButton(tr("完整性校验"), this);
    m_pin = new QPushButton(tr("保留选中"), this);
    m_unpin = new QPushButton(tr("取消保留"), this);
    m_export = new QPushButton(tr("转为下载"), this);
    m_remove = new QPushButton(tr("删除选中"), this);
    m_openDir = new QPushButton(tr("打开缓存目录"), this);
    buttons->addWidget(m_refresh);
    buttons->addWidget(m_verify);
    buttons->addWidget(m_pin);
    buttons->addWidget(m_unpin);
    buttons->addWidget(m_export);
    buttons->addWidget(m_remove);
    buttons->addStretch(1);
    buttons->addWidget(m_openDir);
    layout->addLayout(buttons);

    auto *hint = new QLabel(
        tr("支持 Ctrl/Shift 多选。正在播放的缓存会拒绝删除；标记为“保留”的条目在清理时优先保留。"
           "只有完整缓存可以转为下载。"),
        this);
    hint->setWordWrap(true);
    hint->setEnabled(false);
    layout->addWidget(hint);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    connect(m_refresh, &QPushButton::clicked, this, &CacheCenterDialog::refresh);
    connect(m_verify, &QPushButton::clicked, this, &CacheCenterDialog::verifySelected);
    connect(m_pin, &QPushButton::clicked, this, &CacheCenterDialog::pinSelected);
    connect(m_unpin, &QPushButton::clicked, this, &CacheCenterDialog::unpinSelected);
    connect(m_export, &QPushButton::clicked, this, &CacheCenterDialog::exportSelected);
    connect(m_remove, &QPushButton::clicked, this, &CacheCenterDialog::removeSelected);
    connect(m_openDir, &QPushButton::clicked, this, &CacheCenterDialog::openCacheDirectory);

    refresh();
}

void CacheCenterDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    refresh();
}

/// @brief 重新扫描缓存并保留当前选中路径，避免刷新后选择跳走。
void CacheCenterDialog::refresh()
{
    QStringList selectedPaths;
    for (int row : selectedRows())
        selectedPaths.append(m_entries.at(row).bodyPath);

    m_entries = MediaCache::listEntries();
    m_table->setRowCount(m_entries.size());

    qint64 totalBytes = 0;
    int complete = 0;
    int partial = 0;
    int damaged = 0;
    int pinned = 0;
    int active = 0;
    QVector<int> selectedRowsToRestore;
    for (int row = 0; row < m_entries.size(); ++row) {
        const MediaCache::Entry &entry = m_entries.at(row);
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
            status->setForeground(QColor(QStringLiteral("#e06c75")));
        } else if (!entry.complete) {
            status->setForeground(QColor(QStringLiteral("#d19a66")));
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

    m_summary->setText(tr("共 %1 个条目，占用 %2；完整 %3，未完成 %4，异常 %5，保留 %6，播放中 %7。")
                           .arg(m_entries.size())
                           .arg(formatBytes(totalBytes))
                           .arg(complete)
                           .arg(partial)
                           .arg(damaged)
                           .arg(pinned)
                           .arg(active));
    MVP_LOG_DEBUG(lcApp) << "缓存中心刷新" << m_entries.size() << totalBytes;
    if (m_entries.isEmpty())
        setStatus(tr("缓存目录为空：%1").arg(QDir::toNativeSeparators(MediaCache::rootDir())));
}

QVector<int> CacheCenterDialog::selectedRows() const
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

/// @brief 选中行（无选中时校验全部）：只比较正文实际大小与旁车记录总长。
/// @note 不计算内容哈希：完整缓存是播放器正在读的媒体文件，整段哈希会造成
///       明显 I/O 抖动；大小和元数据一致性已能识别截断/半成品/缺正文。
void CacheCenterDialog::verifySelected()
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
        const MediaCache::Entry &entry = m_entries.at(row);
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

void CacheCenterDialog::pinSelected()
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty()) {
        setStatus(tr("请先选择要保留的条目。"), true);
        return;
    }
    int changed = 0;
    int failed = 0;
    for (int row : rows) {
        if (MediaCache::setPinned(m_entries.at(row).bodyPath, true))
            ++changed;
        else
            ++failed;
    }
    refresh();
    setStatus(tr("已保留 %1 个条目%2。")
                  .arg(changed)
                  .arg(failed > 0 ? tr("，%1 个写入失败").arg(failed) : QString()),
              failed > 0);
    MVP_LOG_INFO(lcApp) << "缓存中心保留条目" << changed << failed;
}

void CacheCenterDialog::unpinSelected()
{
    const QVector<int> rows = selectedRows();
    if (rows.isEmpty()) {
        setStatus(tr("请先选择要取消保留的条目。"), true);
        return;
    }
    int changed = 0;
    int failed = 0;
    for (int row : rows) {
        if (MediaCache::setPinned(m_entries.at(row).bodyPath, false))
            ++changed;
        else
            ++failed;
    }
    refresh();
    setStatus(tr("已取消保留 %1 个条目%2。")
                  .arg(changed)
                  .arg(failed > 0 ? tr("，%1 个写入失败").arg(failed) : QString()),
              failed > 0);
}

void CacheCenterDialog::exportSelected()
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
        const MediaCache::Entry &entry = m_entries.at(row);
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

void CacheCenterDialog::removeSelected()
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
        if (MediaCache::removeCachePath(paths.at(i))) {
            ++removed;
        } else if (i < m_entries.size() && m_entries.at(rows.at(i)).active) {
            ++activeFailed;
        } else {
            failed.append(names.at(i));
        }
    }
    refresh();
    QString message = tr("已删除 %1 个").arg(removed);
    if (activeFailed > 0)
        message += tr("；%1 个正在播放，未删除").arg(activeFailed);
    if (!failed.isEmpty())
        message += tr("；%1 个删除失败：%2")
                       .arg(failed.size())
                       .arg(failed.mid(0, 5).join(QStringLiteral("、")));
    setStatus(message, activeFailed + failed.size() > 0);
    MVP_LOG_INFO(lcApp) << "缓存中心删除条目" << removed << activeFailed
                        << failed.size();
}

void CacheCenterDialog::openCacheDirectory()
{
    const QString root = MediaCache::rootDir();
    if (!QDir().mkpath(root)) {
        setStatus(tr("无法创建缓存目录：%1").arg(QDir::toNativeSeparators(root)), true);
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(root));
}

void CacheCenterDialog::setStatus(const QString &text, bool warning)
{
    m_status->setText(text);
    m_status->setStyleSheet(warning ? QStringLiteral("color:#e06c75;")
                                    : QString());
}

QString CacheCenterDialog::statusText(const MediaCache::Entry &entry)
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

QString CacheCenterDialog::formatBytes(qint64 bytes)
{
    constexpr qint64 kb = 1024;
    constexpr qint64 mb = kb * 1024;
    constexpr qint64 gb = mb * 1024;
    if (bytes >= gb)
        return QStringLiteral("%1 GB").arg(QString::number(double(bytes) / gb, 'f', 2));
    if (bytes >= mb)
        return QStringLiteral("%1 MB").arg(QString::number(double(bytes) / mb, 'f', 1));
    if (bytes >= kb)
        return QStringLiteral("%1 KB").arg(QString::number(double(bytes) / kb, 'f', 1));
    return tr("%1 B").arg(bytes);
}

QString CacheCenterDialog::formatTime(qint64 ms)
{
    if (ms <= 0)
        return QStringLiteral("-");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}
