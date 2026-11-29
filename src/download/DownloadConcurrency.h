#ifndef DOWNLOADCONCURRENCY_H
#define DOWNLOADCONCURRENCY_H

#include <QString>

/// 下载并发策略：设置值为 0 表示“智能推荐”，1–10 表示用户固定路数。
/// 智能值只由 CPU 核数与当前网络类型决定，不在每次测速后反复抖动。
namespace DownloadConcurrency {

constexpr int kSmart = 0;
constexpr int kMin = 1;
constexpr int kMax = 10;
/// 智能推荐的上限。HLS 单任务还会再开多路 Range，超过 4 容易同时压垮源站。
constexpr int kRecommendedMax = 4;

/// 当前智能推荐路数；网络模块不可用时只按 CPU 计算。
int recommended();

/// 把配置值夹到合法范围；0 保留为智能推荐。
int clampMode(int value);

/// 把配置值解析成实际并发数；0 走 recommended()。
int resolve(int value);

/// 当前是否为智能推荐模式。
bool isSmart(int value);

} // namespace DownloadConcurrency

#endif // DOWNLOADCONCURRENCY_H
