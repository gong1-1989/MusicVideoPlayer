#include "util/TransferRate.h"

namespace {
constexpr qint64 kMinimumSampleMs = 250;
constexpr qint64 kIdleTimeoutMs = 5000;
constexpr double kPreviousWeight = 0.6;
constexpr double kInstantWeight = 0.4;
} // namespace

void TransferRate::reset()
{
    m_lastMs = 0;
    m_lastBytes = 0;
    m_bytesPerSecond = 0;
}

bool TransferRate::sample(qint64 bytes, qint64 nowMs)
{
    // 首次采样，或续传点/文件被重置导致字节回退：只重建基线，不产生速度。
    if (m_lastMs == 0 || bytes < m_lastBytes) {
        m_lastMs = nowMs;
        m_lastBytes = bytes;
        if (m_bytesPerSecond == 0)
            return false;
        m_bytesPerSecond = 0;
        return true;
    }

    const qint64 elapsedMs = nowMs - m_lastMs;
    if (bytes == m_lastBytes) {
        if (elapsedMs >= kIdleTimeoutMs && m_bytesPerSecond != 0) {
            m_bytesPerSecond = 0;
            m_lastMs = nowMs;
            return true;
        }
        return false;
    }

    // readyRead 可能在几毫秒内连续触发；不足 250ms 的采样先累积。
    if (elapsedMs < kMinimumSampleMs)
        return false;

    const double instant = double(bytes - m_lastBytes) * 1000.0 / double(elapsedMs);
    const qint64 next = m_bytesPerSecond > 0
        ? qint64(double(m_bytesPerSecond) * kPreviousWeight + instant * kInstantWeight)
        : qint64(instant);
    m_lastMs = nowMs;
    m_lastBytes = bytes;
    if (next == m_bytesPerSecond)
        return false;
    m_bytesPerSecond = next;
    return true;
}
