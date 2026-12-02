/// @file WindowsIntegration.h
/// @brief Windows 桌面集成：文件关联、全局媒体键、任务栏缩略图按钮与跳转列表。
#ifndef WINDOWSINTEGRATION_H
#define WINDOWSINTEGRATION_H

#include <QAbstractNativeEventFilter>
#include <QObject>
#include <QPointer>
#include <QStringList>

class MainWindow;
class PlaybackController;
class QEvent;
class QMainWindow;

/// 把 Qt 播放器接到 Windows 外壳能力上。
/// 所有能力都可关闭：关闭时撤销注册/隐藏按钮，不改变系统默认关联。
/// 非 Windows 平台构造为空实现，调用方无需额外判断。
class WindowsIntegration : public QObject, public QAbstractNativeEventFilter
{
    Q_OBJECT

public:
    WindowsIntegration(MainWindow *window, PlaybackController *player, QObject *parent = nullptr);
    ~WindowsIntegration() override;

    /// 必须在 QApplication 构造前调用：显式 AUMID 才能让跳转列表归到本应用。
    static void setProcessAppUserModelId();

    /// 按当前 AppSettings 重新注册/撤销各项集成能力；设置页保存后调用。
    void applySettings();

    /// 把打开的本地文件写入系统“最近使用”，供任务栏跳转列表展示。
    void noteRecentFiles(const QStringList &files);

protected:
#ifdef Q_OS_WIN
    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result) override;
#endif
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
#ifdef Q_OS_WIN
    void setupTaskbarButtons();
    void updateTaskbarPlayButton();
    void hideTaskbarButtons();
    void showTaskbarButtons();
    void handleHotKey(unsigned int id);
    void handleTaskbarCommand(int id);
#endif

    struct Private;
    Private *d;
};

#endif // WINDOWSINTEGRATION_H
