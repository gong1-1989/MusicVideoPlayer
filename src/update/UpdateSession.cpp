#include "update/UpdateSession.h"

#include "net/HttpClient.h"
#include "update/UpdateDownloader.h"
#include "update/UpdateInstallLauncher.h"
#include "util/Logging.h"

#include <QCoreApplication>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcUpdateSession, "mvp.update.session")

UpdateSession::UpdateSession(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
    , m_controller(new UpdateController(http, this))
{
}

UpdateSession::~UpdateSession() = default;

bool UpdateSession::isDownloading() const
{
    return m_downloader != nullptr;
}

void UpdateSession::lastDownloadProgress(qint64 *received, qint64 *total,
                                         qint64 *bytesPerSecond) const
{
    if (received != nullptr)
        *received = m_received;
    if (total != nullptr)
        *total = m_total;
    if (bytesPerSecond != nullptr)
        *bytesPerSecond = m_rate;
}

void UpdateSession::checkNow(bool honorSkippedVersion)
{
    m_controller->checkNow(honorSkippedVersion);
}

bool UpdateSession::startDownload(QString *error)
{
    const auto fail = [error](const QString &message) {
        if (error != nullptr)
            *error = message;
        return false;
    };

    if (m_downloader != nullptr) {
        MVP_LOG_WARNING(lcUpdateSession) << "更新包已经在下载中，拒绝重复下载";
        return fail(tr("更新包已经在下载中。"));
    }

    const UpdateManifest manifest = m_controller->lastManifest();
    if (manifest.version.isEmpty() || manifest.package.sha256.isEmpty()) {
        MVP_LOG_WARNING(lcUpdateSession) << "没有可用的更新清单，无法开始下载";
        return fail(tr("没有可用的更新清单。"));
    }
    if (!UpdateInstallLauncher::updaterAvailable()) {
        MVP_LOG_WARNING(lcUpdateSession) << "程序目录缺少更新助手，无法安装"
                                        << manifest.version;
        return fail(tr("程序目录缺少 mvp_updater.exe。请下载完整发布包后覆盖安装。"));
    }

    MVP_LOG_INFO(lcUpdateSession) << "开始下载更新包" << manifest.version
                                  << HttpClient::redactUrl(manifest.package.url);
    m_received = 0;
    m_total = 0;
    m_rate = 0;

    m_downloader = new UpdateDownloader(m_http, this);
    connect(m_downloader, &UpdateDownloader::progress, this,
            [this](qint64 received, qint64 total, qint64 bytesPerSecond) {
                m_received = received;
                m_total = total;
                m_rate = bytesPerSecond;
                emit downloadProgress(received, total, bytesPerSecond);
            });
    connect(m_downloader, &UpdateDownloader::finished, this,
            &UpdateSession::handleDownloadFinished);

    emit downloadStarted();
    m_downloader->start(manifest);
    return true;
}

void UpdateSession::cancelDownload()
{
    if (m_downloader != nullptr) {
        MVP_LOG_INFO(lcUpdateSession) << "用户取消更新包下载";
        m_downloader->cancel();
    }
}

/// @brief 下载结束：成功就启动更新助手并退出主程序，失败则把原因交给界面。
/// @note 这套逻辑放在会话里而不是设置页控件里，关闭设置页后下载仍能完成并安装。
void UpdateSession::handleDownloadFinished(bool success, const QString &path,
                                           const QString &error)
{
    if (m_downloader != nullptr) {
        m_downloader->deleteLater();
        m_downloader = nullptr;
    }

    if (!success) {
        MVP_LOG_WARNING(lcUpdateSession) << "更新包下载失败" << error;
        emit downloadFinished(false, path, error);
        return;
    }

    QString launchError;
    if (!UpdateInstallLauncher::launch(m_controller->lastManifest(), path, &launchError)) {
        MVP_LOG_WARNING(lcUpdateSession) << "更新助手启动失败" << launchError << path;
        emit downloadFinished(false, path, tr("无法启动更新助手：%1").arg(launchError));
        return;
    }

    MVP_LOG_INFO(lcUpdateSession) << "更新助手已启动，准备退出主程序" << path;
    emit downloadFinished(true, path, QString());
    QCoreApplication::quit();
}
