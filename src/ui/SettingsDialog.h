#ifndef SETTINGSDIALOG_H
#define SETTINGSDIALOG_H

#include "net/SourceConfig.h"
#include "ui/SourceProbeDialog.h"

#include <QDialog>
#include <QHash>
#include <QVector>

class HttpClient;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class SourceRegistry;
class UpdateSession;
class UpdateSettingsWidget;
class ShortcutSettingsWidget;
QT_BEGIN_NAMESPACE
namespace Ui {
class SettingsDialog;
}
QT_END_NAMESPACE

/// 系统设置：外观主题、窗口尺寸、搜索结果条数、下载上限、全局限速、搜索源管理入口。
/// 音量只保留播放控制条一个入口，设置页不再提供默认音量。
/// 所有可配置项都只在这里出现一次，值写入 AppSettings，调用方读回即可。
/// 界面由 SettingsDialog.ui 描述，这里只做数据填充与读写。
class SettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SettingsDialog(SourceRegistry *registry = nullptr, HttpClient *http = nullptr,
                            QWidget *parent = nullptr, UpdateSession *updateSession = nullptr);
    ~SettingsDialog() override;

protected:
    void accept() override;

private:
    void bindUi();
    void createWindowsIntegrationCard();
    void loadValues();
    void refreshSourcesLabel();
    void openSourceManager();
    void openLicensesFolder();

    Ui::SettingsDialog *ui;
    SourceRegistry *m_registry = nullptr;
    HttpClient *m_http = nullptr;
    QVector<SourceConfig> m_stagedSources;
    bool m_sourcesDirty = false;
    SourceParserSettings m_stagedParserSettings;
    bool m_parserDirty = false;

    QComboBox *m_theme = nullptr;
    QComboBox *m_stageTheme = nullptr;
    QComboBox *m_fontSize = nullptr;
    QComboBox *m_windowSize = nullptr;
    QComboBox *m_searchLimit = nullptr;
    QComboBox *m_downloadLimit = nullptr;
    QComboBox *m_downloadSpeedLimit = nullptr;
    QComboBox *m_concurrentDownloads = nullptr;
    QLineEdit *m_downloadDir = nullptr;
    QPushButton *m_browseDownloadDir = nullptr;
    QCheckBox *m_removePlaybackCache = nullptr;
    QCheckBox *m_sidebarAutoHide = nullptr;
    QCheckBox *m_controlsAutoHide = nullptr;
    QCheckBox *m_preventDisplaySleep = nullptr;
    QCheckBox *m_windowsFileAssociations = nullptr;
    QCheckBox *m_windowsMediaKeys = nullptr;
    QCheckBox *m_windowsTaskbarButtons = nullptr;
    QCheckBox *m_windowsJumpList = nullptr;
    UpdateSettingsWidget *m_updateWidget = nullptr;
    /// 共享更新会话由主窗口传入；为空时（测试或旧调用）本对话框自己建一个。
    UpdateSession *m_updateSession = nullptr;
    UpdateSession *m_ownedUpdateSession = nullptr;
    QLabel *m_sourcesLabel = nullptr;
    QPushButton *m_sourcesButton = nullptr;
    ShortcutSettingsWidget *m_shortcutWidget = nullptr;
};

#endif // SETTINGSDIALOG_H
