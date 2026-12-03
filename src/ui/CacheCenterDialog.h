#ifndef CACHECENTERDIALOG_H
#define CACHECENTERDIALOG_H

#include "cache/MediaCache.h"

#include <QPoint>
#include <QVector>
#include <QWidget>

class DownloadController;
class QLabel;
class QPushButton;
class QShowEvent;
class QTableWidget;

/// 缓存与内容页：展示 media-cache 的完整/未完成条目，支持多选清理、
/// 完整性校验、置顶保留和完整缓存转下载。
/// @note 作为“下载与缓存”窗口的第二个页签嵌入，不再单独创建顶层窗口；
///       播放中的正文由 MediaCache::removeCachePath() 拒绝删除，界面只负责
///       把失败原因反馈给用户。
class CacheCenterWidget : public QWidget
{
    Q_OBJECT

public:
    explicit CacheCenterWidget(DownloadController *downloads, QWidget *parent = nullptr);

    /// 当前扫描到的缓存条目数；窗口标题页签用它显示计数。
    int entryCount() const { return m_entries.size(); }

public slots:
    /// 重新扫描缓存；窗口切到缓存页或用户点“刷新”时调用。
    void refresh();

signals:
    /// 缓存条目数变化，供外层窗口更新页签计数。
    void entriesChanged(int count);

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void updateButtons();
    void verifySelected();
    void togglePinSelected();
    void exportSelected();
    void removeSelected();
    void mergeDuplicates();
    void showContextMenu(const QPoint &pos);

private:
    QVector<int> selectedRows() const;
    bool allSelectedPinned() const;
    void setStatus(const QString &text, bool warning = false);
    static QString statusText(const MediaCache::Entry &entry);
    static QString formatBytes(qint64 bytes);
    static QString formatTime(qint64 ms);

    DownloadController *m_downloads = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_pin = nullptr;
    QPushButton *m_export = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_merge = nullptr;
    QVector<MediaCache::Entry> m_entries;
};

#endif // CACHECENTERDIALOG_H
