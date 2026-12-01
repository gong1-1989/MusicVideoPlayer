#ifndef DOWNLOADRATELIMITER_H
#define DOWNLOADRATELIMITER_H

#include <QElapsedTimer>

/// 全局下载限速器：所有 DownloadTask 共用同一个令牌桶。
/// 0 表示不限速；下载任务只在实际写盘前取令牌，控制链路请求不排队。
class DownloadRateLimiter
{
public:
    /// 设置全局上限（字节/秒）；<=0 表示不限速。
    void setBytesPerSecond(qint64 bytesPerSecond);
    qint64 bytesPerSecond() const { return m_bytesPerSecond; }

    /// 取本次允许读取的字节数。
    /// @param maxBytes 调用方本次最多想读的字节数。
    /// @param retryAfterMs 非空时返回下一次可重试的等待时间（无令牌时）。
    /// @return 允许读取的字节数；0 表示当前无配额。
    qint64 take(qint64 maxBytes, int *retryAfterMs = nullptr);

private:
    qint64 refill(qint64 nowMs);

    qint64 m_bytesPerSecond = 0;
    qint64 m_tokens = 0;
    qint64 m_lastRefillMs = 0;
    QElapsedTimer m_clock;
};

#endif // DOWNLOADRATELIMITER_H
