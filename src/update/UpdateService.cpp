/// @file UpdateService.cpp
/// @brief 拉取官方更新清单并按候选地址顺序回退；只做网络与解析，不负责下载。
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

/// @brief 开始一次检查：清理空/重复地址后按顺序尝试。
/// @note 每次调用都会递增 m_generation；旧请求的迟到回调据此丢弃，
///       避免连续点击“检查更新”时旧结果覆盖新结果。
void UpdateService::check(const QStringList &manifestUrls, const QString &currentVersion)
{
    // 每次检查都开启新代次；旧请求即使成功返回，也不能再写入本轮结果。
    ++m_generation;

    // 配置可能重复或带空白；先去重，避免对同一地址重复请求并重复累积错误。
    QStringList urls;
    for (const QString &text : manifestUrls) {
        const QString trimmed = text.trimmed();
        if (!trimmed.isEmpty() && !urls.contains(trimmed))
            urls.append(trimmed);
    }

    // 没有任何有效地址时直接收口，不再进入异步链路。
    if (urls.isEmpty()) {
        MVP_LOG_WARNING(lcUpdate) << "没有配置有效的更新源，拒绝检查更新";
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("没有配置更新源"));
        return;
    }

    tryNext(urls, currentVersion, 0, QStringList());
}

/// @brief 尝试第 index 个清单地址；失败时记录原因并递归下一个。
/// @param manifestUrls 已去重、非空的候选清单地址。
/// @param currentVersion 当前运行版本，用于比较是否有更新。
/// @param index 当前候选下标。
/// @param errors 已失败地址及原因，用于最终聚合提示。
/// @note 只有全部候选都失败或解析不通过时才发一次 checkFinished(false)。
void UpdateService::tryNext(const QStringList &manifestUrls, const QString &currentVersion,
                            int index, const QStringList &errors)
{
    // 所有候选都失败：把每个地址的失败原因合并成一条，避免用户只看到最后一条。
    if (index >= manifestUrls.size()) {
        // 聚合错误既回给界面，也写日志；否则用户只看到“全部不可用”，
        // 无法判断是 DNS、证书还是清单格式问题。
        MVP_LOG_WARNING(lcUpdate) << "所有更新源均失败：" << errors.join(QStringLiteral("；"));
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("所有更新源均不可用：%1")
                               .arg(errors.join(QStringLiteral("；"))));
        return;
    }

    if (m_http == nullptr) {
        MVP_LOG_WARNING(lcUpdate) << "更新检查失败：HTTP 客户端未初始化";
        emit checkFinished(false, false, UpdateManifest(),
                           QStringLiteral("HTTP 客户端未初始化"));
        return;
    }

    // 非 HTTPS 不发起请求：更新清单是信任根，不能为它降级到明文 HTTP。
    const QUrl url(manifestUrls.at(index));
    if (!UpdateManifest::isSecureUrl(url)) {
        QStringList nextErrors = errors;
        nextErrors.append(QStringLiteral("%1：更新清单地址必须是 HTTPS")
                              .arg(url.host().isEmpty() ? url.toString() : url.host()));
        MVP_LOG_WARNING(lcUpdate) << "更新源被拒绝：非 HTTPS"
                                 << (url.host().isEmpty() ? QStringLiteral("<无效地址>")
                                                          : url.host());
        tryNext(manifestUrls, currentVersion, index + 1, nextErrors);
        return;
    }

    // 快照当前代次；回调可能在新一轮 check 之后才到达，必须按代次丢弃。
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
            // 本轮已被更新的 check 取代：释放响应，旧结果不能覆盖新结果。
            if (generation != guard->m_generation) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }

            // 统一失败出口：把当前地址和原因追加到错误链，再尝试下一个候选。
            auto failAndContinue = [guard, generation, manifestUrls,
                                    currentVersion, index, errors,
                                    url](const QString &reason) {
                if (guard.isNull() || generation != guard->m_generation)
                    return;
                MVP_LOG_WARNING(lcUpdate) << "更新源尝试失败"
                                         << (url.host().isEmpty() ? QStringLiteral("<无效地址>")
                                                                  : url.host())
                                         << reason;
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

            // 读取有上限；超限不解析，按当前源失败处理。
            bool exceeded = false;
            const QByteArray body =
                HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &exceeded);
            reply->deleteLater();

            if (exceeded) {
                failAndContinue(QStringLiteral("更新清单超过大小上限"));
                return;
            }

            // 只有 schema、版本、包地址和哈希都通过，才认为这个源成功。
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
