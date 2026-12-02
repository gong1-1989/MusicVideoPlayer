#ifndef SOURCESUBSCRIPTIONDIALOG_H
#define SOURCESUBSCRIPTIONDIALOG_H

#include "net/SourceConfig.h"

#include <QDialog>
#include <QStringList>
#include <QVector>

class HttpClient;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

/// 搜索源订阅管理：维护配置包 URL 列表，顺序拉取并返回本次收到的源。
/// 只负责“取回并脱敏”，合并/替换由源管理窗口统一决定。
class SourceSubscriptionDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SourceSubscriptionDialog(HttpClient *http, QWidget *parent = nullptr);
    ~SourceSubscriptionDialog() override;

    QVector<SourceConfig> fetchedSources() const { return m_sources; }

protected:
    void accept() override;

private:
    void bindUi();
    void reloadList();
    void addSubscription();
    void removeSubscription();
    void refreshAll();
    void fetchNext();
    void finishFetch();
    void setBusy(bool busy);
    void markResultsStale();

    HttpClient *m_http = nullptr;
    QListWidget *m_list = nullptr;
    QLineEdit *m_urlEdit = nullptr;
    QPushButton *m_btnAdd = nullptr;
    QPushButton *m_btnRemove = nullptr;
    QPushButton *m_btnRefresh = nullptr;
    QPushButton *m_btnApply = nullptr;
    QLabel *m_status = nullptr;

    QStringList m_urls;
    QVector<SourceConfig> m_sources;
    QStringList m_warnings;
    int m_fetchIndex = 0;
    int m_generation = 0;
    bool m_busy = false;
};

#endif // SOURCESUBSCRIPTIONDIALOG_H
