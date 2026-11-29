/// @brief StreamProxy 的 HTTP 头构造、请求解析与错误响应实现。
/// @note 这些函数只依赖 QTcpSocket/QNetworkReply 和缓存条目的公开字段，
///       与代理的连接调度、预取状态机无关，单独放置以收敛主文件体积。
#include "stream/StreamProxy.h"
#include "net/HttpClient.h"
#include "util/Logging.h"

#include <QLoggingCategory>
#include <QNetworkReply>
#include <QStringList>
#include <QTcpSocket>

Q_LOGGING_CATEGORY(lcProxyHttp, "mvp.stream")

namespace {
QByteArray statusReason(int status)
{
    switch (status) {
    case 200:
        return QByteArrayLiteral("OK");
    case 206:
        return QByteArrayLiteral("Partial Content");
    case 301:
        return QByteArrayLiteral("Moved Permanently");
    case 302:
        return QByteArrayLiteral("Found");
    case 400:
        return QByteArrayLiteral("Bad Request");
    case 403:
        return QByteArrayLiteral("Forbidden");
    case 404:
        return QByteArrayLiteral("Not Found");
    case 416:
        return QByteArrayLiteral("Range Not Satisfiable");
    case 500:
        return QByteArrayLiteral("Internal Server Error");
    case 502:
        return QByteArrayLiteral("Bad Gateway");
    default:
        return QByteArrayLiteral("Error");
    }
}

} // namespace

/// @brief 构造缓存响应头（Content-Range/Accept-Ranges 等）。
QByteArray StreamProxy::buildCacheHead(const CacheEntry &entry, int status, qint64 start,
                                       qint64 end) const
{
    QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + ' '
                      + statusReason(status) + "\r\n";
    QByteArray contentType = entry.contentType;
    if (contentType.isEmpty())
        contentType = QByteArrayLiteral("application/octet-stream");
    head += "Content-Type: " + contentType + "\r\n";

    if (status == 416) {
        head += "Content-Range: bytes */" + QByteArray::number(entry.total) + "\r\n";
        head += "Content-Length: 0\r\n";
    } else {
        const qint64 length =
            status == 206 ? qMax<qint64>(0, end - start + 1) : qMax<qint64>(0, entry.total);
        head += "Content-Length: " + QByteArray::number(length) + "\r\n";
        if (status == 206) {
            head += "Content-Range: bytes " + QByteArray::number(start) + '-'
                    + QByteArray::number(end) + '/' + QByteArray::number(entry.total) + "\r\n";
        }
    }

    head += "Accept-Ranges: bytes\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    return head;
}

/// @brief 构造回源响应的头部，补齐 Range 与连接策略所需字段。
QByteArray StreamProxy::buildResponseHead(QNetworkReply *reply, const QUrl &upstream, int status) const
{
    if (status <= 0) {
        MVP_LOG_WARNING(lcProxyHttp) << "回源响应状态无效，按 502 处理" << status
                                    << HttpClient::redactUrl(upstream);
        status = 502;
    }

    const QVariant length = reply->header(QNetworkRequest::ContentLengthHeader);
    const bool hasLength = length.isValid() && length.toLongLong() >= 0;

    // 长度未知时用 HTTP/1.0 + Connection: close，让客户端以连接关闭作为正文结束，
    // 避免 HTTP/1.1 既无 Content-Length 又无 chunked 的歧义。
    QByteArray head = hasLength ? QByteArrayLiteral("HTTP/1.1 ") : QByteArrayLiteral("HTTP/1.0 ");
    head += QByteArray::number(status) + ' ' + statusReason(status) + "\r\n";

    QByteArray contentType;
    const QVariant typeHeader = reply->header(QNetworkRequest::ContentTypeHeader);
    if (typeHeader.isValid())
        contentType = typeHeader.toString().toUtf8();
    if (contentType.isEmpty())
        contentType = guessContentType(upstream);
    head += "Content-Type: " + contentType + "\r\n";

    if (hasLength)
        head += "Content-Length: " + QByteArray::number(length.toLongLong()) + "\r\n";

    const QByteArray contentRange = reply->rawHeader("Content-Range");
    if (!contentRange.isEmpty())
        head += "Content-Range: " + contentRange + "\r\n";

    head += "Accept-Ranges: bytes\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "Connection: close\r\n\r\n";
    return head;
}

/// @brief 向客户端回一个简单的 HTTP 错误响应并关闭连接。
void StreamProxy::replyError(QTcpSocket *client, int status, const QString &reason)
{
    MVP_LOG_WARNING(lcProxyHttp) << "向客户端返回代理错误" << status << reason;
    const QByteArray body = reason.toUtf8();
    QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + ' ' + statusReason(status) + "\r\n";
    head += "Content-Type: text/plain; charset=utf-8\r\n";
    head += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    head += "Connection: close\r\n\r\n";
    client->write(head + body);
    client->disconnectFromHost();
}

/// @brief 解析请求行与常用头部（Range/方法/路径）。
StreamProxy::Request StreamProxy::parseRequest(const QByteArray &payload)
{
    Request request;

    const QList<QByteArray> lines = payload.split('\n');
    if (lines.isEmpty()) {
        MVP_LOG_WARNING(lcProxyHttp) << "代理收到空请求";
        return request;
    }

    const QList<QByteArray> parts = lines.first().trimmed().split(' ');
    if (parts.size() < 2) {
        MVP_LOG_WARNING(lcProxyHttp) << "代理请求行格式无效";
        return request;
    }

    request.method = QString::fromLatin1(parts.at(0));
    request.path = QString::fromLatin1(parts.at(1));

    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.isEmpty())
            break;
        const int colon = line.indexOf(':');
        if (colon <= 0)
            continue;
        const QString key = QString::fromLatin1(line.left(colon)).trimmed().toLower();
        if (key == QLatin1String("range"))
            request.range = QString::fromLatin1(line.mid(colon + 1)).trimmed();
    }

    request.isValid = request.method == QLatin1String("GET")
                   || request.method == QLatin1String("HEAD");
    if (!request.isValid)
        MVP_LOG_WARNING(lcProxyHttp) << "代理拒绝不支持的请求方法" << request.method
                                     << request.path;
    return request;
}

/// @brief 按 URL 后缀推断 Content-Type，未知时回退 octet-stream。
QByteArray StreamProxy::guessContentType(const QUrl &upstream)
{
    static const QHash<QString, QByteArray> types{
        {QStringLiteral("mp3"), QByteArrayLiteral("audio/mpeg")},
        {QStringLiteral("wav"), QByteArrayLiteral("audio/wav")},
        {QStringLiteral("m4a"), QByteArrayLiteral("audio/mp4")},
        {QStringLiteral("aac"), QByteArrayLiteral("audio/aac")},
        {QStringLiteral("flac"), QByteArrayLiteral("audio/flac")},
        {QStringLiteral("ogg"), QByteArrayLiteral("audio/ogg")},
        {QStringLiteral("opus"), QByteArrayLiteral("audio/ogg")},
        {QStringLiteral("mp4"), QByteArrayLiteral("video/mp4")},
        {QStringLiteral("m4v"), QByteArrayLiteral("video/mp4")},
        {QStringLiteral("mkv"), QByteArrayLiteral("video/x-matroska")},
        {QStringLiteral("webm"), QByteArrayLiteral("video/webm")},
        {QStringLiteral("avi"), QByteArrayLiteral("video/x-msvideo")},
        {QStringLiteral("mov"), QByteArrayLiteral("video/quicktime")},
    };

    const QString suffix = upstream.path().section(QLatin1Char('.'), -1).toLower();
    return types.value(suffix, QByteArrayLiteral("application/octet-stream"));
}