#ifndef TRANSFERRATE_H
#define TRANSFERRATE_H

#include <QtGlobal>

/// 传输速度采样器：把累计字节数和采样时间换算成平滑后的字节/秒。
///
/// 采样间隔小于 250ms 时先累积，避免网络小分块让速度剧烈跳动；超过 5 秒
/// 没有新字节则归零，防止把已经停住的速度继续当成实时速度展示。
class TransferRate
{
public:
    /// 清空采样基线；切换下载源或重置文件时必须调用。
    void reset();

    /// 记录一次累计字节数。
    /// @return 是否产生了新的显示速度（含归零）。
    bool sample(qint64 bytes, qint64 nowMs);

    /// 最近一次计算出的平滑速度，单位字节/秒；没有有效采样时为 0。
    qint64 bytesPerSecond() const { return m_bytesPerSecond; }

private:
    qint64 m_lastMs = 0;
    qint64 m_lastBytes = 0;
    qint64 m_bytesPerSecond = 0;
};

#endif // TRANSFERRATE_H
