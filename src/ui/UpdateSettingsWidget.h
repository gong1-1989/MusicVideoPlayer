#ifndef UPDATESETTINGSWIDGET_H
#define UPDATESETTINGSWIDGET_H

#include "update/UpdateController.h"

#include <QWidget>

class HttpClient;
class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;
class UpdateDownloader;

/// 设置页“更新”选项卡：当前版本、自动检查、检查结果、更新说明和官方镜像源，
/// 以及下载完成后交给独立更新助手安装。替换文件、备份和回滚不在主程序内做。
class UpdateSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit UpdateSettingsWidget(HttpClient *http, QWidget *parent = nullptr);

    /// 设置对话框点“确定”时调用；把自动检查写回 AppSettings。
    void save();

private:
    void buildUi();
    void loadValues();
    void startCheck();
    void applyState(UpdateController::State state);
    void applyResult(bool updateAvailable, const QString &error);
    void openReleasePage();
    void openVersionNotes();
    void skipCurrentVersion();
    void beginInstall();
    void cancelInstall();
    void updateDownloadProgress(qint64 received, qint64 total, qint64 bytesPerSecond);
    void downloadFinished(bool success, const QString &path, const QString &error);

    HttpClient *m_http = nullptr;
    UpdateController *m_controller = nullptr;
    UpdateDownloader *m_downloader = nullptr;
    QCheckBox *m_autoCheck = nullptr;
    QLabel *m_currentVersion = nullptr;
    QLabel *m_officialSources = nullptr;
    QLabel *m_status = nullptr;
    QLabel *m_packageInfo = nullptr;
    QLabel *m_notes = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_checkButton = nullptr;
    QPushButton *m_versionNotesButton = nullptr;
    QPushButton *m_installButton = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QPushButton *m_openButton = nullptr;
    QPushButton *m_skipButton = nullptr;
};

#endif // UPDATESETTINGSWIDGET_H
