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
class QAction;
class QComboBox;
class QLabel;
class QPushButton;
class QProgressBar;
class QShowEvent;
class QTabWidget;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

QT_BEGIN_NAMESPACE
namespace Ui {
class DownloadManagerDialog;
}
QT_END_NAMESPACE

/// 下载与缓存窗口：第一页是正在下载/暂停/失败任务，第二页是 media-cache
/// 内容；非模态，下载过程中可以继续用播放器。两个页签共用同一套主题和
/// 窗口入口，但各自保留独立的列与操作语义。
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
        OpenFile,
        OpenFolder,
    };

    void applyHeaderStyle();
    void rebuild();
    void refreshJobs();
    void updateButtons();
    void updateTabLabels();
    void handlePrimaryAction();
    const DownloadJob *selectedJob() const;
    const DownloadJob *jobById(const QString &id) const;
    QStringList selectedIds() const;
    QStringList selectedIdsWithStatus(DownloadJob::Status status) const;
    QString jobIdAt(const QPoint &pos) const;
    void beginDrag();
    void finishDrag();
    void handleDrop(const QPoint &pos, bool *accepted);
    void showContextMenu(const QPoint &pos);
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
    QLabel *m_summary = nullptr;
    QLabel *m_statusLabel = nullptr;
    QPushButton *m_primary = nullptr;
    QPushButton *m_remove = nullptr;
    QToolButton *m_more = nullptr;
    QAction *m_openFileAction = nullptr;
    QAction *m_openFolderAction = nullptr;
    QAction *m_retryAction = nullptr;
    QAction *m_clearCompletedAction = nullptr;
    QComboBox *m_speedCombo = nullptr;
    PrimaryAction m_primaryAction = PrimaryAction::None;
    /// 任务 id 到树行/进度条的映射；进度刷新只改这些已有控件，不再整树重建。
    QHash<QString, QTreeWidgetItem *> m_jobRows;
    QHash<QString, QProgressBar *> m_jobBars;
    QTreeWidgetItem *m_activeGroup = nullptr;
    QTreeWidgetItem *m_completedGroup = nullptr;
    QSet<QString> m_selectedIds;
    QString m_currentId;
    QStringList m_dragIds;
    QPoint m_pressPos;
    QString m_pressId;
    bool m_dragActive = false;
    bool m_pendingRebuild = false;
};

#endif // DOWNLOADMANAGERDIALOG_H
