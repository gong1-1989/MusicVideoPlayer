#include "update/UpdateDownloader.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "storage/StoragePaths.h"
#include "update/UpdateManifest.h"

#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QPointer>
#include <QStorageInfo>
#include <QUrl>

Q_LOGGING_CATEGORY(lcUpdateDownload, "mvp.update")

namespace {

constexpr qint64 kDiskMarginBytes = 64LL * 1024 * 1024;
constexpr int kReadChunkBytes = 256 * 1024;

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024.0), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024.0 * 1024.0), 0, 'f', 2);
}

/// 解析 206 的 Content-Range：bytes 100-199/200。
/// total 可能是 *，此时返回 -1；只要 start 对得上就允许继续。
bool parseContentRange(const QByteArray &value, qint64 *start, qint64 *total)
{
    if (start == nullptr || total == nullptr)
        return false;
    const QString text = QString::fromLatin1(value).trimmed();
    if (!text.startsWith(QStringLiteral("bytes "), Qt::CaseInsensitive))
        return false;
    const QString spec = text.mid(6).trimmed();
    const int slash = spec.indexOf(QLatin1Char('/'));
    if (slash <= 0)
        return false;
    const QString range = spec.left(slash).trimmed();
    const int dash = range.indexOf(QLatin1Char('-'));
    if (dash <= 0)
        return false;
    bool okStart = false;
    bool okTotal = false;
    const qint64 parsedStart = range.left(dash).trimmed().toLongLong(&okStart);
    const QString totalText = spec.mid(slash + 1).trimmed();
    const qint64 parsedTotal = totalText == QStringLiteral("*")
        ? -1
        : totalText.toLongLong(&okTotal);
    if (!okStart || (!okTotal && parsedTotal != -1) || parsedStart < 0)
        return false;
    *start = parsedStart;
    *total = parsedTotal;
    return true;
}

} // namespace

UpdateDownloader::UpdateDownloader(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

UpdateDownloader::~UpdateDownloader()
{
    closeReply();
    if (m_file.isOpen())
        m_file.close();
}

void UpdateDownloader::start(const UpdateManifest &official,
                             const QStringList &mirrorManifestUrls)
{
    cancel();

    m_official = official;
    m_error.clear();
    m_failures.clear();
    m_candidates.clear();
    m_mirrorManifestUrls.clear();
    m_sourceIndex = 0;
    m_mirrorIndex = 0;
    m_finishing = false;
    m_localPath.clear();
    m_expectedSize = official.package.size;

    for (const QUrl &url : official.downloadUrls()) {
        const QString text = url.toString(QUrl::FullyEncoded);
        if (UpdateManifest::isSecureUrl(url) && !m_candidates.contains(text))
            m_candidates.append(text);
    }
    for (const QString &text : mirrorManifestUrls) {
        const QUrl url(text.trimmed());
        if (!UpdateManifest::isSecureUrl(url))
            continue;
        const QString normalized = url.toString(QUrl::FullyEncoded);
        if (!m_mirrorManifestUrls.contains(normalized))
            m_mirrorManifestUrls.append(normalized);
    }

    if (m_expectedSize <= 0 || official.package.sha256.isEmpty()) {
        m_error = QStringLiteral("更新清单缺少有效的安装包信息");
        setState(State::Failed);
        emit finished(false, QString(), m_error);
        return;
    }

    m_directory = QDir(StoragePaths::dataDir())
                      .filePath(QStringLiteral("update/%1").arg(official.version));
    if (!QDir().mkpath(m_directory)) {
        m_error = QStringLiteral("无法创建更新目录：%1").arg(m_directory);
        setState(State::Failed);
        emit finished(false, QString(), m_error);
        return;
    }
    m_partPath = QDir(m_directory).filePath(QStringLiteral("package.zip.part"));
    m_localPath = QDir(m_directory).filePath(QStringLiteral("package.zip"));

    // 上次启动更新助手失败后重试时，已经校验完成的 package.zip 直接复用，
    // 不再重新下载；哈希不一致才删除重下。
    if (QFileInfo(m_localPath).size() == m_expectedSize && verifyLocalPackage()) {
        emit progress(m_expectedSize, m_expectedSize);
        setState(State::Ready);
        emit finished(true, m_localPath, QString());
        return;
    }
    QFile::remove(m_localPath);

    const qint64 existing = QFileInfo(m_partPath).size();
    if (existing > m_expectedSize) {
        QFile::remove(m_partPath);
    } else if (existing == m_expectedSize) {
        // 上一次已经下完但没来得及安装，先验证现有文件，不再重复下载。
        if (preparePartFile(existing, &m_error)) {
            setState(State::Verifying);
            completeVerification();
            return;
        }
        resetPartFile();
    }

    emit progress(0, m_expectedSize);
    tryNextSource();
}

void UpdateDownloader::cancel()
{
    if (m_state == State::Ready || m_state == State::Failed
        || m_state == State::Cancelled) {
        return;
    }
    const bool active = m_state == State::Resolving
        || m_state == State::Downloading
        || m_state == State::Verifying;
    closeReply();
    if (m_file.isOpen())
        m_file.close();
    if (!active)
        return;
    m_error = QStringLiteral("已取消下载");
    setState(State::Cancelled);
    emit finished(false, QString(), m_error);
}

void UpdateDownloader::setState(State state)
{
    if (m_state == state)
        return;
    m_state = state;
    emit stateChanged(state);
}

void UpdateDownloader::tryNextSource()
{
    if (m_state == State::Cancelled || m_state == State::Failed
        || m_state == State::Ready) {
        return;
    }

    if (m_sourceIndex >= m_candidates.size()) {
        if (m_mirrorIndex < m_mirrorManifestUrls.size()) {
            resolveNextMirror();
            return;
        }
        m_error = QStringLiteral("所有更新下载源均不可用：%1")
                      .arg(m_failures.isEmpty() ? QStringLiteral("没有可用地址")
                                                : m_failures.join(QStringLiteral("；")));
        setState(State::Failed);
        emit finished(false, QString(), m_error);
        return;
    }

    const QUrl url(m_candidates.at(m_sourceIndex));
    if (!UpdateManifest::isSecureUrl(url)) {
        m_failures.append(QStringLiteral("%1：安装包地址不是 HTTPS")
                              .arg(url.host().isEmpty() ? url.toString() : url.host()));
        ++m_sourceIndex;
        tryNextSource();
        return;
    }

    startCandidate(url);
}

void UpdateDownloader::resolveNextMirror()
{
    if (m_mirrorIndex >= m_mirrorManifestUrls.size()) {
        tryNextSource();
        return;
    }

    if (m_http == nullptr) {
        m_failures.append(QStringLiteral("HTTP 客户端未初始化"));
        ++m_mirrorIndex;
        resolveNextMirror();
        return;
    }

    const QUrl url(m_mirrorManifestUrls.at(m_mirrorIndex));
    ++m_mirrorIndex;
    setState(State::Resolving);
    qCInfo(lcUpdateDownload) << "解析用户镜像清单：" << HttpClient::redactUrl(url);

    QPointer<UpdateDownloader> guard(this);
    m_http->fetch(
        url, QByteArray(), QHash<QString, QString>(),
        [guard, url](QNetworkReply *reply) {
            if (guard.isNull()) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            if (guard->m_state != State::Resolving) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }

            auto reject = [guard, url](const QString &reason) {
                if (guard.isNull())
                    return;
                guard->m_failures.append(QStringLiteral("%1：%2")
                                             .arg(url.host().isEmpty() ? url.toString()
                                                                       : url.host(),
                                                  reason));
                guard->resolveNextMirror();
            };

            if (reply == nullptr) {
                reject(QStringLiteral("请求失败"));
                return;
            }
            if (!HttpClient::isHttpSuccess(reply)) {
                reject(HttpClient::describeError(reply));
                reply->deleteLater();
                return;
            }
            // HttpClient 为兼容部分媒体站会手动跟随 https→http 重定向；
            // 更新清单不能降级到明文，否则镜像校验和版本判断都可被中间人篡改。
            if (!UpdateManifest::isSecureUrl(reply->url())) {
                reject(QStringLiteral("镜像清单被重定向到非 HTTPS 地址"));
                reply->deleteLater();
                return;
            }

            bool exceeded = false;
            const QByteArray body =
                HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &exceeded);
            reply->deleteLater();
            if (exceeded) {
                reject(QStringLiteral("镜像清单超过大小上限"));
                return;
            }

            UpdateManifest parsed;
            QString parseError;
            if (!parsed.parse(body, &parseError)) {
                reject(parseError);
                return;
            }
            if (!parsed.sameReleaseAs(guard->m_official)) {
                reject(QStringLiteral("镜像清单的版本/大小/SHA-256 与官方清单不一致"));
                return;
            }

            for (const QUrl &candidate : parsed.downloadUrls()) {
                const QString text = candidate.toString(QUrl::FullyEncoded);
                if (UpdateManifest::isSecureUrl(candidate)
                    && !guard->m_candidates.contains(text)) {
                    guard->m_candidates.append(text);
                }
            }
            qCInfo(lcUpdateDownload) << "镜像清单校验通过，新增"
                                     << parsed.downloadUrls().size() << "个候选地址";
            guard->tryNextSource();
        },
        NetLimits::kJsonBytes);
}

void UpdateDownloader::startCandidate(const QUrl &url)
{
    if (m_http == nullptr) {
        failCurrentSource(QStringLiteral("HTTP 客户端未初始化"));
        return;
    }
    closeReply();
    setState(State::Downloading);

    qint64 offset = QFileInfo(m_partPath).size();
    if (offset < 0)
        offset = 0;
    if (offset > m_expectedSize) {
        resetPartFile();
        offset = 0;
    }

    QString error;
    if (!preparePartFile(offset, &error)) {
        failCurrentSource(error);
        return;
    }
    if (!checkDiskSpace(m_expectedSize - offset, &error)) {
        failCurrentSource(error);
        return;
    }

    m_received = offset;
    emit progress(m_received, m_expectedSize);
    qCInfo(lcUpdateDownload) << "开始下载更新包：" << HttpClient::redactUrl(url)
                             << "已有" << offset << "字节，共" << m_expectedSize << "字节";

    QByteArray range;
    if (offset > 0)
        range = QStringLiteral("bytes=%1-").arg(offset).toLatin1();

    QPointer<UpdateDownloader> guard(this);
    m_http->stream(
        url, range, QHash<QString, QString>(),
        [guard, offset](QNetworkReply *reply) {
            if (guard.isNull()) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            guard->handleReply(reply, offset);
        });
}

void UpdateDownloader::handleReply(QNetworkReply *reply, qint64 offset)
{
    if (reply == nullptr) {
        failCurrentSource(QStringLiteral("网络请求失败"));
        return;
    }
    if (m_state != State::Downloading || m_reply != nullptr) {
        reply->deleteLater();
        return;
    }

    m_reply = reply;
    m_finishing = false;

    // 包地址可能在重定向后落到 HTTP CDN；更新包必须全程 HTTPS。
    if (!UpdateManifest::isSecureUrl(reply->url())) {
        closeReply();
        failCurrentSource(QStringLiteral("安装包被重定向到非 HTTPS 地址"));
        return;
    }

    const int status =
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status == 416) {
        // 本地 .part 已越过服务端可返回范围，删掉重来。
        closeReply();
        resetPartFile();
        failCurrentSource(QStringLiteral("服务器拒绝断点续传范围（HTTP 416）"));
        return;
    }
    if (!HttpClient::isHttpSuccess(reply)) {
        const QString reason = HttpClient::describeError(reply);
        closeReply();
        failCurrentSource(reason);
        return;
    }

    if (status == 206) {
        qint64 rangeStart = -1;
        qint64 rangeTotal = -1;
        if (!parseContentRange(reply->rawHeader("Content-Range"), &rangeStart,
                               &rangeTotal)
            || rangeStart != offset) {
            const QString reason = QStringLiteral("服务器返回的断点范围不正确");
            closeReply();
            resetPartFile();
            failCurrentSource(reason);
            return;
        }
        if (rangeTotal > 0 && rangeTotal != m_expectedSize) {
            const QString reason = QStringLiteral("服务器返回的安装包总大小与清单不一致");
            closeReply();
            resetPartFile();
            failCurrentSource(reason);
            return;
        }
    } else if (status == 200 || status == 0) {
        // 服务端忽略了 Range；同一响应里从 0 重写，不额外发一次请求。
        if (offset > 0) {
            if (!m_file.resize(0) || !m_file.seek(0)) {
                const QString reason = QStringLiteral("无法重置本地断点文件");
                closeReply();
                resetPartFile();
                failCurrentSource(reason);
                return;
            }
            m_hash = QCryptographicHash(QCryptographicHash::Sha256);
            offset = 0;
            qCInfo(lcUpdateDownload) << "下载源忽略 Range，改为整包重下";
        }
        m_received = 0;
    } else {
        const QString reason = QStringLiteral("不支持的 HTTP 状态码：%1").arg(status);
        closeReply();
        failCurrentSource(reason);
        return;
    }
    m_received = offset;

    connect(reply, &QNetworkReply::readyRead, this, &UpdateDownloader::writeAvailable);
    connect(reply, &QNetworkReply::finished, this,
            &UpdateDownloader::finishCurrentReply);
    writeAvailable();
    if (reply->isFinished())
        finishCurrentReply();
}

void UpdateDownloader::writeAvailable()
{
    if (m_reply == nullptr || !m_file.isOpen() || m_finishing)
        return;

    while (m_reply->bytesAvailable() > 0) {
        const QByteArray chunk = m_reply->read(kReadChunkBytes);
        if (chunk.isEmpty())
            break;
        if (m_received + chunk.size() > m_expectedSize) {
            const QString reason = QStringLiteral("下载内容超过清单声明的大小");
            closeReply();
            resetPartFile();
            failCurrentSource(reason);
            return;
        }
        if (!m_file.write(chunk)) {
            const QString reason = QStringLiteral("写入断点文件失败：%1")
                                       .arg(m_file.errorString());
            closeReply();
            failCurrentSource(reason);
            return;
        }
        m_hash.addData(chunk);
        m_received += chunk.size();
        emit progress(m_received, m_expectedSize);
    }
}

void UpdateDownloader::finishCurrentReply()
{
    if (m_finishing || m_reply == nullptr)
        return;

    // 先把 reply 里残余的 readyRead 数据写完，再封口；writeAvailable 自己
    // 可能因写盘失败切到下一个源，所以调用后必须重新检查 m_reply。
    writeAvailable();
    if (m_reply == nullptr || m_finishing)
        return;
    m_finishing = true;

    QNetworkReply *reply = m_reply;
    m_reply = nullptr;

    QString reason;
    if (reply->error() != QNetworkReply::NoError)
        reason = HttpClient::describeError(reply);
    reply->deleteLater();

    if (m_file.isOpen()) {
        m_file.flush();
        m_file.close();
    }

    if (!reason.isEmpty()) {
        m_finishing = false;
        failCurrentSource(reason);
        return;
    }
    if (m_received != m_expectedSize) {
        m_finishing = false;
        failCurrentSource(QStringLiteral("下载未完成：已收到 %1 字节，应为 %2 字节")
                              .arg(m_received)
                              .arg(m_expectedSize));
        return;
    }

    m_finishing = false;
    setState(State::Verifying);
    completeVerification();
}

void UpdateDownloader::failCurrentSource(const QString &reason)
{
    if (m_state == State::Cancelled || m_state == State::Failed
        || m_state == State::Ready) {
        return;
    }
    closeReply();
    if (m_file.isOpen())
        m_file.close();
    m_finishing = false;

    const QUrl current = m_sourceIndex < m_candidates.size()
        ? QUrl(m_candidates.at(m_sourceIndex))
        : QUrl();
    m_failures.append(QStringLiteral("%1：%2")
                          .arg(current.host().isEmpty() ? current.toString()
                                                        : current.host(),
                               reason));
    qCWarning(lcUpdateDownload) << "更新源失败：" << reason
                                << "下一源索引" << m_sourceIndex + 1;
    ++m_sourceIndex;
    tryNextSource();
}

void UpdateDownloader::completeVerification()
{
    if (m_state == State::Cancelled || m_state == State::Failed)
        return;

    if (m_file.isOpen())
        m_file.close();

    const QString actual = QString::fromLatin1(m_hash.result().toHex());
    if (actual.compare(m_official.package.sha256, Qt::CaseInsensitive) != 0) {
        qCWarning(lcUpdateDownload) << "安装包 SHA-256 校验失败，实际" << actual
                                    << "期望" << m_official.package.sha256;
        QFile::remove(m_partPath);
        m_hash = QCryptographicHash(QCryptographicHash::Sha256);
        m_received = 0;
        m_failures.append(QStringLiteral("SHA-256 校验失败"));
        ++m_sourceIndex;
        tryNextSource();
        return;
    }

    QFile::remove(m_localPath);
    if (!QFile::rename(m_partPath, m_localPath)) {
        // 极少数文件系统不允许 rename；保留 .part 也能交给更新助手。
        qCWarning(lcUpdateDownload) << "无法把断点文件重命名为 package.zip，继续使用"
                                     << m_partPath;
        m_localPath = m_partPath;
    }

    qCInfo(lcUpdateDownload) << "更新包下载并校验完成：" << m_localPath
                             << "SHA-256" << actual;
    setState(State::Ready);
    emit finished(true, m_localPath, QString());
}

bool UpdateDownloader::verifyLocalPackage()
{
    QFile file(m_localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        qCWarning(lcUpdateDownload) << "无法读取已下载的更新包：" << m_localPath
                                    << file.errorString();
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(kReadChunkBytes);
        if (chunk.isEmpty())
            break;
        hash.addData(chunk);
    }
    file.close();
    const QString actual = QString::fromLatin1(hash.result().toHex());
    if (actual.compare(m_official.package.sha256, Qt::CaseInsensitive) != 0) {
        qCWarning(lcUpdateDownload) << "已下载的更新包 SHA-256 不匹配，将重新下载："
                                    << m_localPath << "实际" << actual;
        return false;
    }
    qCInfo(lcUpdateDownload) << "复用已校验完成的更新包：" << m_localPath;
    return true;
}

void UpdateDownloader::resetPartFile()
{
    if (m_file.isOpen())
        m_file.close();
    QFile::remove(m_partPath);
    m_hash = QCryptographicHash(QCryptographicHash::Sha256);
    m_received = 0;
}

bool UpdateDownloader::preparePartFile(qint64 offset, QString *error)
{
    if (error != nullptr)
        error->clear();
    if (m_file.isOpen())
        m_file.close();
    m_file.setFileName(m_partPath);
    if (!m_file.open(QIODevice::ReadWrite)) {
        if (error != nullptr)
            *error = QStringLiteral("无法打开断点文件：%1").arg(m_file.errorString());
        return false;
    }

    m_hash = QCryptographicHash(QCryptographicHash::Sha256);
    if (offset > 0) {
        if (!m_file.seek(0)) {
            if (error != nullptr)
                *error = QStringLiteral("无法读取已有断点文件");
            return false;
        }
        qint64 remaining = offset;
        while (remaining > 0) {
            const QByteArray chunk = m_file.read(qMin<qint64>(remaining, kReadChunkBytes));
            if (chunk.isEmpty()) {
                if (error != nullptr)
                    *error = QStringLiteral("已有断点文件不完整");
                return false;
            }
            m_hash.addData(chunk);
            remaining -= chunk.size();
        }
    }
    if (!m_file.seek(offset)) {
        if (error != nullptr)
            *error = QStringLiteral("无法定位断点文件写入位置");
        return false;
    }
    m_received = offset;
    return true;
}

bool UpdateDownloader::checkDiskSpace(qint64 remaining, QString *error) const
{
    if (error != nullptr)
        error->clear();
    if (remaining <= 0)
        return true;

    const QStorageInfo storage(m_directory);
    if (!storage.isValid() || !storage.isReady())
        return true; // 无法获取容量时不阻断下载，写入失败会再报错。
    const qint64 available = storage.bytesAvailable();
    if (available < remaining + kDiskMarginBytes) {
        if (error != nullptr) {
            *error = QStringLiteral("磁盘空间不足：还需要 %1，当前可用 %2")
                         .arg(formatBytes(remaining + kDiskMarginBytes),
                              formatBytes(available));
        }
        return false;
    }
    return true;
}

void UpdateDownloader::closeReply()
{
    QNetworkReply *reply = m_reply;
    m_reply = nullptr;
    if (reply == nullptr)
        return;
    reply->disconnect(this);
    reply->abort();
    reply->deleteLater();
}
