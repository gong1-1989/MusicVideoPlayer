#include "ui/WindowChrome.h"

#include <QWidget>

#ifdef Q_OS_WIN
#  include <windows.h>

namespace {

using DwmSetWindowAttributeFn = HRESULT(WINAPI *)(HWND, DWORD, LPCVOID, DWORD);

/// dwmapi 只在真正调用时才加载，避免多一个链接依赖
DwmSetWindowAttributeFn dwmSetWindowAttribute()
{
    static DwmSetWindowAttributeFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        if (HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll")) {
            // 先转成 void* 再转函数指针，避免 GCC 的 -Wcast-function-type 警告
            fn = reinterpret_cast<DwmSetWindowAttributeFn>(
                reinterpret_cast<void *>(::GetProcAddress(dwm, "DwmSetWindowAttribute")));
        }
    }
    return fn;
}

/// 让 DWM 按新属性整条重画标题栏：最大化时最小化再还原，普通窗口把宽度撑 1px 再收回
void rebuildNonClient(HWND hwnd)
{
    if (::IsZoomed(hwnd)) {
        ::ShowWindow(hwnd, SW_MINIMIZE);
        ::ShowWindow(hwnd, SW_RESTORE);
    } else {
        RECT rc;
        ::GetWindowRect(hwnd, &rc);
        const int width = rc.right - rc.left;
        const int height = rc.bottom - rc.top;
        ::SetWindowPos(hwnd, nullptr, 0, 0, width + 1, height,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        ::SetWindowPos(hwnd, nullptr, 0, 0, width, height,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

} // namespace
#endif

namespace WindowChrome {

void apply(QWidget *window, bool dark, const QColor &captionColor, const QColor &textColor)
{
#ifdef Q_OS_WIN
    if (window == nullptr)
        return;

    const HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (hwnd == nullptr)
        return;

    const DwmSetWindowAttributeFn setAttribute = dwmSetWindowAttribute();
    if (setAttribute == nullptr)
        return;

    // DWMWA_USE_IMMERSIVE_DARK_MODE：Win10 1809 起可用，属性号老版本是 19，20 是新号，
    // 两个都设一遍，失败的那个系统会自己返回 E_INVALIDARG，不影响另一个。
    //
    // 切到深色时必须先写 0 再写 1：DWM 对“已经是 1 再写 1”不做任何重算，浅→深切换时
    // 深色标题栏会一直不生效（标题栏仍按浅色缓存画，打开设置失活后变成白底黑字）。
    // 先关再开能让 DWM 看到一次真实的状态变化，从而按深色重画。
    const DWORD darkFlag = dark ? 1u : 0u;
    if (dark) {
        const DWORD offFlag = 0u;
        setAttribute(hwnd, 20, &offFlag, sizeof(offFlag));
        setAttribute(hwnd, 19, &offFlag, sizeof(offFlag));
    }
    setAttribute(hwnd, 20, &darkFlag, sizeof(darkFlag));
    setAttribute(hwnd, 19, &darkFlag, sizeof(darkFlag));

    // DWMWA_CAPTION_COLOR(35) / DWMWA_TEXT_COLOR(36)：Win11 22H2 起支持，
    // 其它版本会直接拒绝，保持系统默认（深/浅）配色即可。
    if (captionColor.isValid()) {
        const COLORREF caption =
            RGB(captionColor.red(), captionColor.green(), captionColor.blue());
        setAttribute(hwnd, 35, &caption, sizeof(caption));
    }
    if (textColor.isValid()) {
        const COLORREF text = RGB(textColor.red(), textColor.green(), textColor.blue());
        setAttribute(hwnd, 36, &text, sizeof(text));
    }

    // Win10 19045 实测：只发 SWP_FRAMECHANGED、只 RedrawWindow 都压不住已缓存的标题栏，
    // 深浅状态真的变了时再补一次非客户区重建，保证切换当场就换成新标题栏。
    static QHash<quintptr, bool> knownDark;
    const quintptr key = reinterpret_cast<quintptr>(hwnd);
    const bool darkChanged = knownDark.contains(key) && knownDark.value(key) != dark;
    knownDark.insert(key, dark);
    if (darkChanged)
        rebuildNonClient(hwnd);
#else
    Q_UNUSED(window)
    Q_UNUSED(dark)
    Q_UNUSED(captionColor)
    Q_UNUSED(textColor)
#endif
}

} // namespace WindowChrome
