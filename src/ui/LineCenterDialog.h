#ifndef LINECENTERDIALOG_H
#define LINECENTERDIALOG_H

#include "core/LineCenterStore.h"
#include "media/MediaItem.h"

#include <QDialog>
#include <QNetworkReply>
#include <QPointer>
#include <QUrl>
#include <QVector>

class QCloseEvent;
class QLabel;
class QNetworkAccessManager;
class QPushButton;
class QShowEvent;
class QTableWidget;

/// 多源线路中心：在播放前查看某条目的候选线路、手动测速、记录最近成功/失败，
/// 并对手动锁定线路做持久化。
/// @note 只做“播放前选线”，不参与播放中的自动切线路；锁定后启动失败不会换线。
class LineCenterDialog : public QDialog
{
    Q_OBJECT

public:
    explicit LineCenterDialog(const MediaItem &item, QWidget *parent = nullptr);

    /// 当前窗口展示的条目；主窗口用身份判断重复点击是否同一项。
    MediaItem item() const { return m_item; }

signals:
    /// 用户要求用某条线路立即播放；主窗口按条目身份定位播放行。
    void playLineRequested(const MediaItem &item, const QUrl &line);

protected:
    void showEvent(QShowEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private slots:
    void refresh();
    void probeAll();
    void lockSelected();
    void unlockSelected();
    void playSelected();

private:
    struct LineRow
    {
        QUrl url;
        QString key;
        QString typeText;
        QString title;
        QString addressText;
        LineCenterStore::LineState state;
    };

    void rebuildRows();
    void updateRow(int row);
    void updateSummary();
    void updateButtons();
    int selectedRow() const;
    void setStatus(const QString &text, bool warning = false);
    bool cancelProbes();
    void startNextProbe();
    void launchProbe(int row);
    static QString typeTextFor(const QUrl &url);
    static QString lineTitle(const QUrl &url);
    static QString formatLatency(qint64 latencyMs);
    static QString formatResult(const LineCenterStore::LineState &state,
                                bool locked);
    static QString formatStamp(qint64 ms);

    MediaItem m_item;
    QNetworkAccessManager *m_network = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_hint = nullptr;
    QLabel *m_status = nullptr;
    QPushButton *m_probe = nullptr;
    QPushButton *m_lock = nullptr;
    QPushButton *m_unlock = nullptr;
    QPushButton *m_play = nullptr;

    QVector<LineRow> m_rows;
    QString m_lockedKey;
    QVector<QPointer<QNetworkReply>> m_replies;
    QVector<int> m_probeQueue;
    int m_generation = 0;
    int m_runningProbes = 0;
    int m_probeTotal = 0;
    int m_probeDone = 0;
    int m_probeSuccess = 0;
};

#endif // LINECENTERDIALOG_H
