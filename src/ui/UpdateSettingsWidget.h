#ifndef UPDATESETTINGSWIDGET_H
#define UPDATESETTINGSWIDGET_H

#include "update/UpdateController.h"

#include <QWidget>

class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;
class UpdateSession;

/// 设置页“更新”选项卡：当前版本、自动检查、检查结果、更新说明和官方镜像源。
/// 检查和下载都由共享的 UpdateSession 执行，本控件只负责显示和转发按钮，
/// 因此关闭系统设置不会中断下载，重新打开会接着显示进度。
class UpdateSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit UpdateSettingsWidget(UpdateSession *session, QWidget *parent = nullptr);

    /// 设置对话框点“确定”时调用；把自动检查写回 AppSettings。
    void save();

private:
    void buildUi();
    void loadValues();
    /// 根据共享会话的当前状态刷新界面（重新打开设置页时用）。
    void syncFromSession();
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
    void showDownloadProgress(qint64 received, qint64 total, qint64 bytesPerSecond);
    void refreshCacheInfo();
    void clearUpdateCache();
    void removeRollbackBackup();
    void rollbackToPreviousVersion();

    UpdateSession *m_session = nullptr;
    QCheckBox *m_autoCheck = nullptr;
    QLabel *m_currentVersion = nullptr;
    QLabel *m_officialSources = nullptr;
    QLabel *m_status = nullptr;
    QLabel *m_packageInfo = nullptr;
    QLabel *m_notes = nullptr;
    QLabel *m_cacheInfo = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_checkButton = nullptr;
    QPushButton *m_versionNotesButton = nullptr;
    QPushButton *m_clearCacheButton = nullptr;
    QPushButton *m_removeBackupButton = nullptr;
    QPushButton *m_rollbackButton = nullptr;
    QPushButton *m_installButton = nullptr;
    QPushButton *m_cancelButton = nullptr;
    QPushButton *m_openButton = nullptr;
    QPushButton *m_skipButton = nullptr;
};

#endif // UPDATESETTINGSWIDGET_H
