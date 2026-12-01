#ifndef HTTPCLIENT_H
#define HTTPCLIENT_H

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QUrl>

#include <functional>

#include "net/NetLimits.h"

class QNetworkAccessManager;
class QNetworkReply;

/// 统一网络入口：集中管理 UA、Referer、Cookie、超时与重定向策略，
/// 业务模块不再各自拼请求头。
class HttpClient : public QObject
{
    Q_OBJECT

public:
    using ReplyHandler = std::function<void(QNetworkReply *)>;
    /// 每一跳请求创建后的通知，用于需要主动中止在途请求的调用方。
    using CreatedHandler = std::function<void(QNetworkReply *)>;

    explicit HttpClient(QObject *parent = nullptr);

    /// 额外请求头（各源自定义的头、Cookie 等）会覆盖默认头。
    /// maxBytes 是接收过程中的硬上限：超过即中止，避免异常响应先占满内存。
    QNetworkReply *get(const QUrl &url, const QByteArray &range = QByteArray(),
                       const QHash<QString, QString> &headers = {},
                       qint64 maxBytes = NetLimits::kJsonBytes,
                       const QUrl &sourceOrigin = QUrl());
    QNetworkReply *postForm(const QUrl &url, const QByteArray &body,
                            const QHash<QString, QString> &headers = {},
                            qint64 maxBytes = NetLimits::kJsonBytes,
                            const QUrl &sourceOrigin = QUrl());
    QNetworkReply *postJson(const QUrl &url, const QByteArray &body,
                            const QHash<QString, QString> &headers = {},
                            qint64 maxBytes = NetLimits::kJsonBytes,
                            const QUrl &sourceOrigin = QUrl());

    /// 手动跟随重定向（含 https→http 降级），把最终可读的 reply 交给 onReady。
    /// onReady 只调用一次；重定向超限或目标协议不被允许时回调 nullptr。
    void fetch(const QUrl &url, const QByteArray &range, const ReplyHandler &onReady);
    void fetch(const QUrl &url, const QByteArray &range,
               const QHash<QString, QString> &headers, const ReplyHandler &onReady);
    void fetch(const QUrl &url, const QByteArray &range,
               const QHash<QString, QString> &headers, const ReplyHandler &onReady,
               qint64 maxBytes, const QUrl &sourceOrigin = QUrl());

    /// 与 fetch 相同，但在最终响应头到达时立即回调，正文仍可继续 readyRead。
    /// 用于流式代理/下载；调用方负责连接 readyRead、finished 并 deleteLater。
    /// onCreated 在每一跳请求创建后立即回调，便于调用方在取消时主动 abort。
    void stream(const QUrl &url, const QByteArray &range,
                const QHash<QString, QString> &headers, const ReplyHandler &onReady,
                const QUrl &sourceOrigin = QUrl(),
                const CreatedHandler &onCreated = {});

    /// 给一个已经在跑的 reply 追加接收上限。流式接口在识别出“这是播放列表”
    /// 之后用它，避免把 m3u8 当音视频无限缓冲。
    static void limitReplySize(QNetworkReply *reply, qint64 maxBytes);

    /// 中止当前实例上所有在途请求。只应由“自己持有 HttpClient”的调用方使用，
    /// 例如网页影视源：共享实例上调用会误伤其它搜索源的请求。
    void abortAll();

    static bool isHttpSuccess(QNetworkReply *reply);
    static QString describeError(QNetworkReply *reply);
    /// 统一 UA：线路测速等直接发请求的模块必须与播放代理使用同一个标识，
    /// 否则 CDN 可能对测速返回 403，误判成线路不可用。
    static QString userAgent();
    /// 读取整个响应体；超过 limit 时不读取并置 exceeded，避免把超大响应
    /// 整段复制进内存。调用方需自行把 exceeded 转成用户可见错误。
    static QByteArray readAllLimited(QNetworkReply *reply, qint64 limit,
                                     bool *exceeded = nullptr);
    /// 日志里隐藏签名/令牌类 query，只保留参数名
    static QString redactUrl(const QUrl &url);

private:
    void fetchInternal(const QUrl &url, const QByteArray &range,
                       const QHash<QString, QString> &headers,
                       const ReplyHandler &onReady, int hop, bool deliverOnHeaders,
                       qint64 maxBytes, const QUrl &sourceOrigin,
                       const CreatedHandler &onCreated = {});
    QNetworkReply *trackReply(QNetworkReply *reply, qint64 maxBytes = 0);

    QNetworkAccessManager *m_nam;
    QSet<QNetworkReply *> m_activeReplies;
};

#endif // HTTPCLIENT_H
