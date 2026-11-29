#include "update/UpdateController.h"

#include "net/HttpClient.h"
#include "settings/AppSettings.h"
#include "update/UpdateService.h"
#include "util/Logging.h"

#include <QCoreApplication>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcUpdateController, "mvp.update")

namespace {
QString stateName(UpdateController::State state)
{
    switch (state) {
    case UpdateController::State::Idle:
        return QStringLiteral("空闲");
    case UpdateController::State::Checking:
        return QStringLiteral("检查中");
    case UpdateController::State::UpToDate:
        return QStringLiteral("已是最新");
    case UpdateController::State::UpdateAvailable:
        return QStringLiteral("发现新版本");
    case UpdateController::State::Failed:
        return QStringLiteral("检查失败");
    }
    return QStringLiteral("未知");
}
} // namespace

UpdateController::UpdateController(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_service(new UpdateService(http, this))
{
    connect(m_service, &UpdateService::checkFinished, this,
            [this](bool success, bool updateAvailable,
                   const UpdateManifest &manifest, const QString &error) {
                if (!success) {
                    MVP_LOG_WARNING(lcUpdateController) << "检查更新失败" << error;
                    m_manifest = UpdateManifest();
                    m_error = error;
                    setState(State::Failed);
                    emit checkCompleted(false, error);
                    return;
                }

                m_manifest = manifest;
                m_error.clear();

                const bool skipped =
                    m_honorSkippedVersion
                    && !AppSettings::updateSkippedVersion().isEmpty()
                    && AppSettings::updateSkippedVersion() == manifest.version;

                if (updateAvailable && !skipped) {
                    MVP_LOG_INFO(lcUpdateController) << "发现可用更新" << manifest.version;
                    setState(State::UpdateAvailable);
                    emit checkCompleted(true, QString());
                } else {
                    if (updateAvailable && skipped)
                        MVP_LOG_INFO(lcUpdateController) << "新版本已被用户跳过"
                                                         << manifest.version;
                    else
                        MVP_LOG_INFO(lcUpdateController) << "当前已是最新版本"
                                                         << manifest.version;
                    setState(State::UpToDate);
                    emit checkCompleted(false, QString());
                }
            });
}

void UpdateController::checkNow(bool honorSkippedVersion)
{
    if (m_state == State::Checking)
        return;

    MVP_LOG_INFO(lcUpdateController) << "开始检查更新，尊重跳过版本" << honorSkippedVersion;
    m_honorSkippedVersion = honorSkippedVersion;
    m_manifest = UpdateManifest();
    m_error.clear();
    setState(State::Checking);

    m_service->check(AppSettings::updateOfficialManifestUrls(),
                     QCoreApplication::applicationVersion());
}

void UpdateController::setState(State state)
{
    if (m_state == state)
        return;
    MVP_LOG_DEBUG(lcUpdateController) << "更新状态变化" << stateName(m_state) << "->"
                                      << stateName(state);
    m_state = state;
    emit stateChanged(state);
}
