#include "update/UpdateController.h"

#include "net/HttpClient.h"
#include "settings/AppSettings.h"
#include "update/UpdateService.h"

#include <QCoreApplication>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcUpdateController, "mvp.update")

UpdateController::UpdateController(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_service(new UpdateService(http, this))
{
    connect(m_service, &UpdateService::checkFinished, this,
            [this](bool success, bool updateAvailable,
                   const UpdateManifest &manifest, const QString &error) {
                if (!success) {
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
                    setState(State::UpdateAvailable);
                    emit checkCompleted(true, QString());
                } else {
                    setState(State::UpToDate);
                    emit checkCompleted(false, QString());
                }
            });
}

void UpdateController::checkNow(bool honorSkippedVersion)
{
    if (m_state == State::Checking)
        return;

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
    m_state = state;
    emit stateChanged(state);
}
