#ifndef DOWNLOADMANAGERDIALOG_H
#define DOWNLOADMANAGERDIALOG_H

#include "download/DownloadJob.h"

#include <QDialog>
#include <QPoint>
#include <QPointer>
#include <QSet>
#include <QStringList>

class DownloadManager;
class QComboBox;
class QLabel;
class QPushButton;
class QShowEvent;
class QTreeWidget;
class QTreeWidgetItem;

QT_BEGIN_NAMESPACE
namespace Ui {
class DownloadManagerDialog;
}
QT_END_NAMESPACE

/// 下载管理器窗口：上半区是正在下载/暂停/失败任务，下半区是已完成历史。
/// 非模态窗口，下载过程中可以继续用播放器；任务状态变化时自动刷新。
/// 支持多选、批量暂停/继续/移除、拖拽调整队列顺序、全局限速和计划下载。
class DownloadManagerDialog : public QDialog
{
    Q_OBJECT

public:
    explicit DownloadManagerDialog(DownloadManager *manager, QWidget *parent = nullptr);
    ~DownloadManagerDialog() override;
    /// 下载入队、完成、失败等过程提示在下载管理器内显示。
    void setStatusMessage(const QString &text);

protected:
    void showEvent(QShowEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void applyHeaderStyle();
    void rebuild();
    void updateButtons();
    const DownloadJob *selectedJob() const;
    const DownloadJob *jobById(const QString &id) const;
    QStringList selectedIds() const;
    QStringList selectedIdsWithStatus(DownloadJob::Status status) const;
    QString jobIdAt(const QPoint &pos) const;
    void beginDrag();
    void finishDrag();
    void handleDrop(const QPoint &pos, bool *accepted);
    void scheduleSelected();
    void clearScheduleSelected();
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
    QTreeWidget *m_tree = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_statusLabel = nullptr;
    QPushButton *m_openFile = nullptr;
    QPushButton *m_openFolder = nullptr;
    QPushButton *m_retry = nullptr;
    QPushButton *m_pause = nullptr;
    QPushButton *m_resume = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_clearCompleted = nullptr;
    QComboBox *m_speedCombo = nullptr;
    QPushButton *m_scheduleButton = nullptr;
    QPushButton *m_clearScheduleButton = nullptr;
    QSet<QString> m_selectedIds;
    QString m_currentId;
    QStringList m_dragIds;
    QPoint m_pressPos;
    QString m_pressId;
    bool m_dragActive = false;
    bool m_pendingRebuild = false;
};

#endif // DOWNLOADMANAGERDIALOG_H
