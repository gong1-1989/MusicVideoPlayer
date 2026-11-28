#ifndef UPDATE_CONTROLLER_H
#define UPDATE_CONTROLLER_H

#include "update/UpdateManifest.h"

#include <QObject>
#include <QString>

class HttpClient;
class UpdateService;

/// 更新检查的状态机与界面无关的入口。
/// 设置页和主窗口都通过它检查；自动检查可以把“用户已跳过版本”纳入判断，
/// 手动检查仍然会显示被跳过的版本，避免用户以为检查坏了。
class UpdateController : public QObject
{
    Q_OBJECT

public:
    enum class State {
        Idle,
        Checking,
        UpToDate,
        UpdateAvailable,
        Failed
    };
    Q_ENUM(State)

    explicit UpdateController(HttpClient *http, QObject *parent = nullptr);

    /// honorSkippedVersion=true 时，用户跳过的版本不进入“有新版本”状态；
    /// 主窗口启动自动检查用 true，设置页手动检查用 false。
    void checkNow(bool honorSkippedVersion = false);

    State state() const { return m_state; }
    UpdateManifest lastManifest() const { return m_manifest; }
    QString lastError() const { return m_error; }

signals:
    void stateChanged(UpdateController::State state);
    /// updateAvailable=false 且 error 为空表示“已是最新版本”。
    void checkCompleted(bool updateAvailable, const QString &error);

private:
    void setState(State state);

    UpdateService *m_service = nullptr;
    State m_state = State::Idle;
    UpdateManifest m_manifest;
    QString m_error;
    bool m_honorSkippedVersion = false;
};

Q_DECLARE_METATYPE(UpdateController::State)

#endif // UPDATE_CONTROLLER_H
