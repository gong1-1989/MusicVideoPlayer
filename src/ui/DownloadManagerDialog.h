#ifndef DOWNLOADMANAGERDIALOG_H
#define DOWNLOADMANAGERDIALOG_H

#include "download/DownloadJob.h"

#include <QDialog>
#include <QHash>
#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QStringList>

class CacheCenterWidget;
class DownloadController;
class DownloadManager;
class QLabel;
class QPushButton;
class QProgressBar;
class QShowEvent;
class QTabWidget;
class QTreeWidget;
class QTreeWidgetItem;

QT_BEGIN_NAMESPACE
namespace Ui {
class DownloadManagerDialog;
}
QT_END_NAMESPACE

/// 下载与缓存窗口：第一页是未完成任务（下载中/排队/暂停/失败），第二页
/// 是已完成记录，第三页是 media-cache 内容；非模态，下载过程中可以继续
/// 用播放器。未完成页和已完成页各自保留独立按钮与右键菜单，避免批量操作
/// 跨状态误用。
class DownloadManagerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit DownloadManagerDialog(DownloadManager *manager,
                                   DownloadController *downloads,
                                   QWidget *parent = nullptr);
    ~DownloadManagerDialog() override;
    /// 下载入队、完成、失败等过程提示在下载管理器内显示。
    void setStatusMessage(const QString &text);

protected:
    void showEvent(QShowEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    enum class PrimaryAction {
        None,
        RetryFailed,
        Pause,
        Resume,
    };

    void applyHeaderStyle();
    void configureTree(QTreeWidget *tree, bool completedList);
    void rebuild();
    void refreshJobs();
    void updateButtons();
    void updateCompletedButtons();
    void updateTabLabels();
    void handlePrimaryAction();
    QTreeWidget *taskTreeForCurrentPage() const;
    const DownloadJob *selectedJob() const;
    const DownloadJob *jobById(const QString &id) const;
    /// 已完成记录在列表里显示的名称：播放缓存还在后台清理时追加“清理中”，
    /// 让用户明白该记录为什么还没消失。
    QString completedDisplayName(const DownloadJob &job) const;
    /// 选中项里还有多少条正在后台清理缓存（用于禁用“移除记录”）。
    int pendingCleanupCount(const QStringList &ids) const;
    QStringList selectedIdsIn(const QTreeWidget *tree) const;
    QStringList selectedIds() const;
    QStringList selectedUserPausedIds() const;
    QStringList selectedIdsWithStatus(DownloadJob::Status status) const;
    QString jobIdAt(const QPoint &pos) const;
    void beginDrag();
    void finishDrag();
    void handleDrop(const QPoint &pos, bool *accepted);
    void showContextMenu(const QPoint &pos);
    void showCompletedContextMenu(const QPoint &pos);
    void openSelectedFile();
    void openSelectedFolder();
    void retrySelected();
    void pauseSelected();
    void resumeSelected();
    void removeSelected();
    void clearCompleted();

    DownloadManager *m_manager = nullptr;
    Ui::DownloadManagerDialog *ui;
    QTabWidget *m_tabs = nullptr;
    CacheCenterWidget *m_cachePage = nullptr;
    QTreeWidget *m_tree = nullptr;
    QTreeWidget *m_completedTree = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_completedSummary = nullptr;
    QLabel *m_statusLabel = nullptr;
    QPushButton *m_primary = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_completedOpenFile = nullptr;
    QPushButton *m_completedOpenFolder = nullptr;
    QPushButton *m_completedRemove = nullptr;
    QPushButton *m_completedClear = nullptr;
    PrimaryAction m_primaryAction = PrimaryAction::None;
    /// 任务 id 到树行/进度条的映射；未完成与已完成任务各自只出现在一页，
    /// 因此两张树可以共用同一份 id 索引。
    QHash<QString, QTreeWidgetItem *> m_jobRows;
    QHash<QString, QProgressBar *> m_jobBars;
    QSet<QString> m_selectedIds;
    QString m_currentId;
    QStringList m_dragIds;
    QPoint m_pressPos;
    QString m_pressId;
    bool m_dragActive = false;
    bool m_pendingRebuild = false;
};

#endif // DOWNLOADMANAGERDIALOG_H
