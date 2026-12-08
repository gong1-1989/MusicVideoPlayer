/// @file DiagnosticsDialog.h
/// @brief 播放与日志诊断面板：只读实时日志、过滤、打开日志目录与导出诊断包。
/// @note 第一版不把日志写入内存环形缓冲；只按偏移读取当前日志文件，
///       避免诊断功能反过来改变日志系统的 flush 和线程行为。
#ifndef DIAGNOSTICSDIALOG_H
#define DIAGNOSTICSDIALOG_H

#include <QDialog>
#include <QJsonObject>
#include <QStringList>

class PlaybackController;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QTimer;

class DiagnosticsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit DiagnosticsDialog(PlaybackController *player, QWidget *parent = nullptr);

private slots:
    /// 后台统计完缓存树后继续导出：统计不能放在界面线程，分片缓存上万文件
    /// 会把整个窗口冻住。
    void onTreeStatsReady(qint64 totalBytes, int files, int completeMarkers,
                          int partialMarkers, int resumeMarkers);

private:
    void buildUi();
    void reloadLog();
    void populateLogChoices();
    void loadLog(const QString &path, bool liveLog);
    void rebuildView();
    void followLog();
    void updateModuleChoices();
    void updateStatus(const QString &message = QString());
    void exportPackage();
    void openLogDirectory();

    QJsonObject buildSummary() const;
    QJsonObject buildSettingsSnapshot() const;
    QJsonObject buildPlaybackSnapshot() const;
    QJsonObject buildCacheSnapshot(const QJsonObject &treeStats) const;

    PlaybackController *m_player = nullptr;
    /// 本次进程正在写入的日志；与下拉框选中的历史日志区分，决定是否跟随。
    QString m_liveLogPath;
    QString m_logPath;
    bool m_liveSelected = true;
    qint64 m_offset = 0;
    QStringList m_lines;
    /// 导出进行中：统计与压缩是两段异步，重复点击必须被忽略。
    bool m_exporting = false;
    QString m_exportTarget;

    QPlainTextEdit *m_view = nullptr;
    QComboBox *m_logChoice = nullptr;
    QComboBox *m_level = nullptr;
    QComboBox *m_module = nullptr;
    QLineEdit *m_keyword = nullptr;
    QCheckBox *m_follow = nullptr;
    QLabel *m_path = nullptr;
    QLabel *m_status = nullptr;
    QTimer *m_timer = nullptr;
};

#endif // DIAGNOSTICSDIALOG_H
