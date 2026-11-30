#include "util/ScreenWakeGuard.h"

#include "util/Logging.h"

#include <QString>

Q_LOGGING_CATEGORY(lcScreenWake, "mvp.screenwake")

#ifdef Q_OS_WIN
// PowerCreateRequest/PowerSetRequest 从 Windows 7 起可用；显式声明目标版本，
// 避免 MinGW 头文件按默认宏裁掉这些声明。
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

ScreenWakeGuard::ScreenWakeGuard() = default;

ScreenWakeGuard::~ScreenWakeGuard()
{
    release();
}

bool ScreenWakeGuard::shouldHold(const MediaItem &item, QMediaPlayer::PlaybackState state,
                                 bool windowVisible, bool enabled)
{
    return enabled && windowVisible && item.isValid() && item.type == MediaType::Video
           && state == QMediaPlayer::PlayingState;
}

bool ScreenWakeGuard::setActive(bool active)
{
    if (active == m_active)
        return m_active;
    if (active) {
        m_active = acquire();
        return m_active;
    }
    release();
    m_active = false;
    return false;
}

bool ScreenWakeGuard::acquire()
{
#ifdef Q_OS_WIN
    REASON_CONTEXT reason{};
    reason.Version = POWER_REQUEST_CONTEXT_VERSION;
    reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    reason.Reason.SimpleReasonString =
        const_cast<LPWSTR>(L"MusicVideoPlayer 正在播放视频");

    HANDLE request = PowerCreateRequest(&reason);
    if (request != nullptr && request != INVALID_HANDLE_VALUE) {
        const BOOL displaySet = PowerSetRequest(request, PowerRequestDisplayRequired);
        const BOOL systemSet =
            displaySet ? PowerSetRequest(request, PowerRequestSystemRequired) : FALSE;
        if (displaySet && systemSet) {
            m_powerRequest = request;
            MVP_LOG_INFO(lcScreenWake) << "已申请阻止熄屏" << "PowerRequest";
            return true;
        }
        const DWORD error = GetLastError();
        if (displaySet)
            PowerClearRequest(request, PowerRequestDisplayRequired);
        CloseHandle(request);
        MVP_LOG_WARNING(lcScreenWake) << "PowerRequest 申请失败，改用执行状态回退"
                                      << "错误码" << int(error);
    } else {
        MVP_LOG_WARNING(lcScreenWake) << "PowerCreateRequest 失败，改用执行状态回退"
                                      << "错误码" << int(GetLastError());
    }

    // 回退路径必须与 release() 在同一个 GUI 线程执行；ES_CONTINUOUS 会一直
    // 保持，直到显式用 ES_CONTINUOUS 清零，不能靠定时器反复续期。
    if (SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
        != 0) {
        m_executionStateHeld = true;
        MVP_LOG_INFO(lcScreenWake) << "已申请阻止熄屏" << "SetThreadExecutionState";
        return true;
    }
    MVP_LOG_WARNING(lcScreenWake) << "阻止熄屏申请失败" << "错误码"
                                  << int(GetLastError());
    return false;
#else
    // 非 Windows 平台保持无操作，避免把平台 API 混进界面层。
    return false;
#endif
}

void ScreenWakeGuard::release()
{
#ifdef Q_OS_WIN
    const bool wasActive = m_active;
    if (m_powerRequest != nullptr) {
        HANDLE request = static_cast<HANDLE>(m_powerRequest);
        PowerClearRequest(request, PowerRequestDisplayRequired);
        PowerClearRequest(request, PowerRequestSystemRequired);
        CloseHandle(request);
        m_powerRequest = nullptr;
    }
    if (m_executionStateHeld) {
        SetThreadExecutionState(ES_CONTINUOUS);
        m_executionStateHeld = false;
    }
    if (wasActive)
        MVP_LOG_INFO(lcScreenWake) << "已释放阻止熄屏";
#else
    // 非 Windows 平台没有需要释放的系统请求。
#endif
    m_active = false;
}
