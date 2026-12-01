/// @file DownloadRateLimiter.cpp
/// @brief 全局限速令牌桶实现。
#include "download/DownloadRateLimiter.h"
#include "util/Logging.h"

#include <QLoggingCategory>
#include <QtGlobal>

Q_LOGGING_CATEGORY(lcDownloadRateLimiter, "mvp.download")

/// @brief 更新全局速率并重置令牌。
/// @note 调整后从满桶开始，用户改设置后不会先卡住半秒。
void DownloadRateLimiter::setBytesPerSecond(qint64 bytesPerSecond)
{
    m_bytesPerSecond = qMax<qint64>(0, bytesPerSecond);
    m_tokens = m_bytesPerSecond;
    m_lastRefillMs = -1;
    if (m_bytesPerSecond > 0 && !m_clock.isValid())
        m_clock.start();
    MVP_LOG_INFO(lcDownloadRateLimiter) << "全局下载限速更新为" << m_bytesPerSecond
                                       << "字节/秒（0 表示不限速）";
}

/// @brief 按经过时间补充令牌，桶容量限制为 1 秒流量。
qint64 DownloadRateLimiter::refill(qint64 nowMs)
{
    if (m_bytesPerSecond <= 0)
        return 0;
    if (!m_clock.isValid()) {
        m_clock.start();
        m_lastRefillMs = -1;
    }
    if (m_lastRefillMs < 0) {
        m_lastRefillMs = nowMs;
        return m_tokens;
    }
    const qint64 elapsed = nowMs - m_lastRefillMs;
    if (elapsed > 0) {
        const qint64 added = (m_bytesPerSecond * elapsed) / 1000;
        m_tokens = qMin(m_bytesPerSecond, m_tokens + added);
        m_lastRefillMs = nowMs;
    }
    return m_tokens;
}

/// @brief 取当前可读配额；无配额时给出下一次重试延迟。
qint64 DownloadRateLimiter::take(qint64 maxBytes, int *retryAfterMs)
{
    if (maxBytes <= 0)
        return 0;
    if (m_bytesPerSecond <= 0)
        return maxBytes;

    if (!m_clock.isValid())
        m_clock.start();
    const qint64 tokens = refill(m_clock.elapsed());
    if (tokens <= 0) {
        if (retryAfterMs != nullptr) {
            // 至少等 1 个字节的配额，低速档也要让定时器有机会再次取令牌。
            const qint64 waitMs = qMax<qint64>(1, (1000 + m_bytesPerSecond - 1)
                                                       / m_bytesPerSecond);
            *retryAfterMs = int(qMin<qint64>(waitMs, 1000));
        }
        return 0;
    }

    const qint64 granted = qMin(maxBytes, tokens);
    m_tokens -= granted;
    if (retryAfterMs != nullptr)
        *retryAfterMs = 0;
    return granted;
}
