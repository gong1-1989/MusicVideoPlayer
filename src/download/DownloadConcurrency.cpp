/// @file DownloadConcurrency.cpp
/// @brief CPU/网络类型驱动的下载并发推荐实现。
#include "download/DownloadConcurrency.h"

#include <QNetworkInformation>
#include <QThread>

#include <algorithm>

namespace {

/// @brief 按逻辑核心数给出基础路数。
/// @note 下载主要是网络 I/O，但 HLS 合并、AES 解密和文件落盘会吃 CPU；
///       因此细分成 2/3/4 档，而不是按核心数线性放大。
int cpuBaseConcurrency()
{
    int cores = QThread::idealThreadCount();
    if (cores <= 0)
        cores = 4;
    if (cores <= 4)
        return 2;
    if (cores <= 8)
        return 3;
    return 4;
}

/// @brief 按当前网络传输类型给基础路数封顶。
/// @note 计费网络或蜂窝网络优先省流量、减少连接失败，直接压到 1 路；
///       Wi-Fi 保留基础值但不高于 3 路；有线网络不额外限制。
int networkCap()
{
    // 只加载一次默认后端；失败时 Qt 会返回 nullptr，按无网络信息处理。
    static const bool backendLoaded[] = {QNetworkInformation::loadDefaultBackend()};
    Q_UNUSED(backendLoaded);
    QNetworkInformation *info = QNetworkInformation::instance();
    if (info == nullptr)
        return DownloadConcurrency::kRecommendedMax;

    if (info->isMetered())
        return 1;

    switch (info->transportMedium()) {
    case QNetworkInformation::TransportMedium::Cellular:
        return 1;
    case QNetworkInformation::TransportMedium::WiFi:
        return 3;
    case QNetworkInformation::TransportMedium::Ethernet:
        return DownloadConcurrency::kRecommendedMax;
    default:
        return DownloadConcurrency::kRecommendedMax;
    }
}

} // namespace

namespace DownloadConcurrency {

int recommended()
{
    return std::clamp(std::min(cpuBaseConcurrency(), networkCap()), kMin, kRecommendedMax);
}

int clampMode(int value)
{
    return std::clamp(value, kSmart, kMax);
}

int resolve(int value)
{
    const int mode = clampMode(value);
    return mode == kSmart ? recommended() : mode;
}

bool isSmart(int value)
{
    return clampMode(value) == kSmart;
}

} // namespace DownloadConcurrency
