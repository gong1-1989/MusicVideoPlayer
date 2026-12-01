#ifndef CACHECENTERDIALOG_H
#define CACHECENTERDIALOG_H

#include "cache/MediaCache.h"

#include <QDialog>
#include <QVector>

class DownloadController;
class QLabel;
class QPushButton;
class QShowEvent;
class QTableWidget;

/// 缓存与内容中心：展示 media-cache 的完整/未完成条目，支持多选清理、
/// 完整性校验、置顶保留和完整缓存转下载。
/// @note 非模态窗口；播放中的正文由 MediaCache::removeCachePath() 拒绝删除，
///       界面只负责把失败原因反馈给用户。
class CacheCenterDialog : public QDialog
{
    Q_OBJECT

public:
    explicit CacheCenterDialog(DownloadController *downloads, QWidget *parent = nullptr);

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void refresh();
    void verifySelected();
    void pinSelected();
    void unpinSelected();
    void exportSelected();
    void removeSelected();
    void openCacheDirectory();

private:
    QVector<int> selectedRows() const;
    void setStatus(const QString &text, bool warning = false);
    static QString statusText(const MediaCache::Entry &entry);
    static QString formatBytes(qint64 bytes);
    static QString formatTime(qint64 ms);

    DownloadController *m_downloads = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_refresh = nullptr;
    QPushButton *m_verify = nullptr;
    QPushButton *m_pin = nullptr;
    QPushButton *m_unpin = nullptr;
    QPushButton *m_export = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_openDir = nullptr;
    QVector<MediaCache::Entry> m_entries;
};

#endif // CACHECENTERDIALOG_H
