/// @file UpdateDownloader.cpp
/// @brief 官方安装包的断点续传、多源回退与 SHA-256 校验；不负责启动更新助手。
#include "update/UpdateDownloader.h"
#include "util/Logging.h"

#include "net/HttpClient.h"
#include "storage/StoragePaths.h"
#include "update/UpdateManifest.h"

#include <QDateTime>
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

/// @brief 用已验证的官方清单启动下载；优先复用已校验完成的 package.zip。
/// @note 候选地址只保留 HTTPS 且去重；下载目录固定为 Data/update/<版本>/。
void UpdateDownloader::start(const UpdateManifest &official)
{
    cancel();

    m_official = official;
    m_error.clear();
    m_failures.clear();
    m_candidates.clear();
    m_sourceIndex = 0;
    m_finishing = false;
    m_localPath.clear();
    m_expectedSize = official.package.size;
    m_rate.reset();

    for (const QUrl &url : official.downloadUrls()) {
        const QString text = url.toString(QUrl::FullyEncoded);
        if (UpdateManifest::isSecureUrl(url) && !m_candidates.contains(text))
            m_candidates.append(text);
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
        emit progress(m_expectedSize, m_expectedSize, 0);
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
            emit progress(m_expectedSize, m_expectedSize, 0);
            setState(State::Verifying);
            completeVerification();
            return;
        }
        resetPartFile();
    }

    emit progress(0, m_expectedSize, 0);
    tryNextSource();
}

void UpdateDownloader::cancel()
{
    if (m_state == State::Ready || m_state == State::Failed
        || m_state == State::Cancelled) {
        return;
    }
    const bool active = m_state == State::Downloading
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

/// @brief 尝试下一个候选源；无效地址只记失败，不发起请求。
/// @note 只要没有取消/失败/就绪就继续；全部失败时统一发 finished(false)。
void UpdateDownloader::tryNextSource()
{
    if (m_state == State::Cancelled || m_state == State::Failed
        || m_state == State::Ready) {
        return;
    }

    if (m_sourceIndex >= m_candidates.size()) {
        m_error = QStringLiteral("所有官方下载源均不可用：%1")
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

/// @brief 为单个候选地址准备断点文件与磁盘空间，然后发 Range 请求。
/// @note offset 取 .part 现有大小；超过清单声明大小时丢弃并从头下载。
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
    m_rate.reset();
    emit progress(m_received, m_expectedSize, 0);
    MVP_LOG_INFO(lcUpdateDownload) << "开始下载更新包：" << HttpClient::redactUrl(url)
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

/// @brief 校验重定向、HTTP 状态和 Content-Range，再接入 readyRead。
/// @note 200/0 视为服务端忽略 Range，当前响应直接从头重写，不额外发请求。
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
            m_rate.reset();
            MVP_LOG_INFO(lcUpdateDownload) << "下载源忽略 Range，改为整包重下";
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

/// @brief 把当前 reply 的可读数据写入 .part，同时累计 SHA-256。
/// @note 超过清单大小或写盘失败时立即切下一源，不把半截数据交给校验。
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
        // QFile::write() 可能只写入部分字节；旧代码只判断“是否为 0”，
        // 短写时会把未落盘的数据也计入 m_received，断点文件与实际进度错位，
        // 续传后可能拼出损坏安装包。这里必须写满整个 chunk 再更新进度。
        qint64 chunkOffset = 0;
        while (chunkOffset < chunk.size()) {
            const qint64 written = m_file.write(chunk.constData() + chunkOffset,
                                                chunk.size() - chunkOffset);
            if (written <= 0) {
                const QString reason = QStringLiteral("写入断点文件失败：%1")
                                           .arg(m_file.errorString());
                closeReply();
                resetPartFile();
                failCurrentSource(reason);
                return;
            }
            chunkOffset += written;
        }
        m_hash.addData(chunk);
        m_received += chunk.size();
        m_rate.sample(m_received, QDateTime::currentMSecsSinceEpoch());
        emit progress(m_received, m_expectedSize, m_rate.bytesPerSecond());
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

/// @brief 记录当前源失败原因，关闭文件/响应后切到下一个源。
/// @note 已取消/已失败/已就绪时直接返回，避免重复发 finished。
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
    MVP_LOG_WARNING(lcUpdateDownload) << "更新源失败：" << reason
                                << "下一源索引" << m_sourceIndex + 1;
    ++m_sourceIndex;
    tryNextSource();
}

/// @brief 校验完整 SHA-256；失败删除 .part 并换源，成功发布 package.zip。
/// @note rename 失败时保留 .part 路径交给更新助手，仍按成功处理。
void UpdateDownloader::completeVerification()
{
    if (m_state == State::Cancelled || m_state == State::Failed)
        return;

    if (m_file.isOpen())
        m_file.close();

    const QString actual = QString::fromLatin1(m_hash.result().toHex());
    if (actual.compare(m_official.package.sha256, Qt::CaseInsensitive) != 0) {
        MVP_LOG_WARNING(lcUpdateDownload) << "安装包 SHA-256 校验失败，实际" << actual
                                    << "期望" << m_official.package.sha256;
        QFile::remove(m_partPath);
        m_hash = QCryptographicHash(QCryptographicHash::Sha256);
        m_received = 0;
        m_rate.reset();
        m_failures.append(QStringLiteral("SHA-256 校验失败"));
        ++m_sourceIndex;
        tryNextSource();
        return;
    }

    QFile::remove(m_localPath);
    if (!QFile::rename(m_partPath, m_localPath)) {
        // 极少数文件系统不允许 rename；保留 .part 也能交给更新助手。
        MVP_LOG_WARNING(lcUpdateDownload) << "无法把断点文件重命名为 package.zip，继续使用"
                                     << m_partPath;
        m_localPath = m_partPath;
    }

    MVP_LOG_INFO(lcUpdateDownload) << "更新包下载并校验完成：" << m_localPath
                             << "SHA-256" << actual;
    setState(State::Ready);
    emit finished(true, m_localPath, QString());
}

bool UpdateDownloader::verifyLocalPackage()
{
    QFile file(m_localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        MVP_LOG_WARNING(lcUpdateDownload) << "无法读取已下载的更新包：" << m_localPath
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
        MVP_LOG_WARNING(lcUpdateDownload) << "已下载的更新包 SHA-256 不匹配，将重新下载："
                                    << m_localPath << "实际" << actual;
        return false;
    }
    MVP_LOG_INFO(lcUpdateDownload) << "复用已校验完成的更新包：" << m_localPath;
    return true;
}

void UpdateDownloader::resetPartFile()
{
    if (m_file.isOpen())
        m_file.close();
    if (QFileInfo::exists(m_partPath) && !QFile::remove(m_partPath)) {
        // 删不掉旧断点时后续 preparePartFile 仍会从旧前缀重建哈希；
        // 留下日志，避免源码回退原因完全不可见。
        MVP_LOG_WARNING(lcUpdateDownload) << "无法删除旧断点文件：" << m_partPath;
    }
    m_hash = QCryptographicHash(QCryptographicHash::Sha256);
    m_received = 0;
    m_rate.reset();
}

/// @brief 打开 .part，并从已有前缀重建 SHA-256 后定位到 offset。
/// @return 打开、前缀读取和定位都成功返回 true。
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

/// @brief 预检剩余空间，额外保留 64 MB 余量。
/// @note 无法读取容量时不阻断下载，实际写入失败会再报错。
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
