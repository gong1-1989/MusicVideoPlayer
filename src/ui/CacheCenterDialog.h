#ifndef CACHECENTERDIALOG_H
#define CACHECENTERDIALOG_H

#include "cache/MediaCache.h"

#include <QHash>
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
    /// 后台统计回来的条目目录体积；回填后只重排表格，不再触发新扫描。
    void applyDirectorySizes(const QHash<QString, qint64> &sizes);
    /// 后台删除重复副本的回报；成功后刷新列表。
    void onCacheRemovalFinished(const QString &requestId, bool ok, const QString &detail);

private:
    QVector<int> selectedRows() const;
    bool allSelectedPinned() const;
    void setStatus(const QString &text, bool warning = false);
    /// 用现有 m_directorySizes 重建表格；refresh() 会先清缓存再走这里。
    void rebuildRows();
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
    /// 影视条目目录 -> 递归体积；由 CacheIoService 在后台线程算好后回填。
    QHash<QString, qint64> m_directorySizes;
    /// 合并重复副本的删除正在后台执行；期间忽略再次点击。
    bool m_mergePending = false;
};

#endif // CACHECENTERDIALOG_H
