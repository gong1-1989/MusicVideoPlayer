#ifndef SCREENWAKEGUARD_H
#define SCREENWAKEGUARD_H

#include "media/MediaItem.h"

#include <QMediaPlayer>

/// 播放器持有期间阻止 Windows 因空闲关闭显示器/进入睡眠。
/// @note 只在 GUI 线程使用。Power Request 是进程级的；
///       回退的 SetThreadExecutionState 是线程级的，申请和释放必须在同一线程。
class ScreenWakeGuard
{
public:
    ScreenWakeGuard();
    ~ScreenWakeGuard();

    ScreenWakeGuard(const ScreenWakeGuard &) = delete;
    ScreenWakeGuard &operator=(const ScreenWakeGuard &) = delete;

    /// 幂等切换：重复申请/重复释放都不会叠加系统请求。
    /// @return 切换后是否处于“已持有”状态；申请失败时为 false。
    bool setActive(bool active);

    bool isActive() const { return m_active; }

    /// 纯策略：只有开关开启、窗口可见、正在播放影视时才需要阻止熄屏。
    /// 音乐播放、暂停、停止、最小化都允许系统按原定时器熄屏。
    static bool shouldHold(const MediaItem &item, QMediaPlayer::PlaybackState state,
                           bool windowVisible, bool enabled);

private:
    bool acquire();
    void release();

    bool m_active = false;
#ifdef Q_OS_WIN
    /// PowerCreateRequest 返回的句柄；为空表示当前走 SetThreadExecutionState 回退。
    void *m_powerRequest = nullptr;
    bool m_executionStateHeld = false;
#endif
};

#endif // SCREENWAKEGUARD_H
