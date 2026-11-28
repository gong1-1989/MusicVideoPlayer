#ifndef UPDATESETTINGSWIDGET_H
#define UPDATESETTINGSWIDGET_H

#include "update/UpdateController.h"

#include <QWidget>

class HttpClient;
class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;

/// 设置页“更新”选项卡：当前版本、自动检查、检查结果、更新说明和下载镜像。
/// 本阶段只做“检查 + 展示 + 镜像登记”，安装包下载和替换由后续更新助手接入；
/// 因此这里不会启动任何进程，也不会写程序目录。
class UpdateSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit UpdateSettingsWidget(HttpClient *http, QWidget *parent = nullptr);

    /// 设置对话框点“确定”时调用；把自动检查和镜像列表写回 AppSettings。
    void save();

private:
    void buildUi();
    void loadValues();
    bool addMirrorFromEditor();
    void removeSelectedMirror();
    void clearMirrors();
    void startCheck();
    void applyState(UpdateController::State state);
    void applyResult(bool updateAvailable, const QString &error);
    void openReleasePage();
    void skipCurrentVersion();
    QStringList mirrorUrls() const;
    QString normalizeManifestUrl(const QString &text, QString *error) const;

    HttpClient *m_http = nullptr;
    UpdateController *m_controller = nullptr;
    QCheckBox *m_autoCheck = nullptr;
    QLabel *m_currentVersion = nullptr;
    QLabel *m_officialSources = nullptr;
    QLabel *m_status = nullptr;
    QLabel *m_packageInfo = nullptr;
    QLabel *m_notes = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_checkButton = nullptr;
    QPushButton *m_openButton = nullptr;
    QPushButton *m_skipButton = nullptr;
    QListWidget *m_mirrorList = nullptr;
    QLineEdit *m_mirrorEdit = nullptr;
    QPushButton *m_addMirrorButton = nullptr;
    QPushButton *m_removeMirrorButton = nullptr;
    QPushButton *m_clearMirrorsButton = nullptr;
};

#endif // UPDATESETTINGSWIDGET_H
