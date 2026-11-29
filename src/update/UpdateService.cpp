#include "update/UpdateService.h"
#include "util/Logging.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"

#include <QLoggingCategory>
#include <QNetworkReply>
#include <QPointer>
#include <QUrl>

Q_LOGGING_CATEGORY(lcUpdate, "mvp.update")

UpdateService::UpdateService(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
    qRegisterMetaType<UpdateManifest>("UpdateManifest");
}

void UpdateService::check(const QStringList &manifestUrls, const QString &currentVersion)
{
    ++m_generation;

    QStringList urls;
    for (const QString &text : manifestUrls) {
        const QString trimmed = text.trimmed();
        if (!trimmed.isEmpty() && !urls.contains(trimmed))
            urls.append(trimmed);
    }

    if (urls.isEmpty()) {
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("没有配置更新源"));
        return;
    }

    tryNext(urls, currentVersion, 0, QStringList());
}

void UpdateService::tryNext(const QStringList &manifestUrls, const QString &currentVersion,
                            int index, const QStringList &errors)
{
    if (index >= manifestUrls.size()) {
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("所有更新源均不可用：%1")
                               .arg(errors.join(QStringLiteral("；"))));
        return;
    }

    if (m_http == nullptr) {
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("HTTP 客户端未初始化"));
        return;
    }

    const QUrl url(manifestUrls.at(index));
    if (!UpdateManifest::isSecureUrl(url)) {
        QStringList nextErrors = errors;
        nextErrors.append(QStringLiteral("%1：更新清单地址必须是 HTTPS")
                              .arg(url.host().isEmpty() ? url.toString() : url.host()));
        tryNext(manifestUrls, currentVersion, index + 1, nextErrors);
        return;
    }

    const int generation = m_generation;
    QPointer<UpdateService> guard(this);
    m_http->fetch(
        url, QByteArray(), QHash<QString, QString>(),
        [guard, generation, manifestUrls, currentVersion, index, errors,
         url](QNetworkReply *reply) {
            if (guard.isNull()) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            if (generation != guard->m_generation) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }

            auto failAndContinue = [guard, generation, manifestUrls,
                                    currentVersion, index, errors,
                                    url](const QString &reason) {
                if (guard.isNull() || generation != guard->m_generation)
                    return;
                QStringList nextErrors = errors;
                nextErrors.append(QStringLiteral("%1：%2")
                                      .arg(url.host().isEmpty() ? url.toString()
                                                                : url.host(),
                                           reason));
                guard->tryNext(manifestUrls, currentVersion, index + 1,
                               nextErrors);
            };

            if (reply == nullptr) {
                failAndContinue(QStringLiteral("请求失败"));
                return;
            }

            if (!HttpClient::isHttpSuccess(reply)) {
                failAndContinue(HttpClient::describeError(reply));
                reply->deleteLater();
                return;
            }

            bool exceeded = false;
            const QByteArray body =
                HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &exceeded);
            reply->deleteLater();

            if (exceeded) {
                failAndContinue(QStringLiteral("更新清单超过大小上限"));
                return;
            }

            UpdateManifest manifest;
            QString parseError;
            if (!manifest.parse(body, &parseError)) {
                failAndContinue(parseError);
                return;
            }

            QString versionError;
            const bool available = manifest.isNewerThan(currentVersion, &versionError);
            if (!versionError.isEmpty()) {
                failAndContinue(versionError);
                return;
            }

            MVP_LOG_INFO(lcUpdate) << "更新清单检查成功：" << url.host()
                             << "版本" << manifest.version
                             << "当前版本" << currentVersion
                             << "有新版本" << available;
            emit guard->checkFinished(true, available, manifest, QString());
        },
        NetLimits::kJsonBytes);
}
