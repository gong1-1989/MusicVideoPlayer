#include "ui/WindowChrome.h"

#include <QColor>
#include <QCoreApplication>
#include <QEvent>
#include <QHash>
#include <QObject>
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

/// 深浅切换后让 DWM 彻底重算整条标题栏（含“非激活”那一份缓存）。
/// 以前只把宽度撑 1px 再收回：那只重算“激活态”配色，浅→深切换后再打开对话框，
/// DWM 仍按浅色的非激活配色画出一条白标题栏。
/// 现在先 cloak 再 uncloak：DWM 在取消遮蔽时重新读取窗口属性重画整窗；
/// 再补 SWP_FRAMECHANGED + 强制重画非客户区，最后走一遍失活/激活消息，
/// 让两种状态的标题栏都按新主题重算。
void rebuildNonClient(HWND hwnd)
{
    if (DwmSetWindowAttributeFn setAttribute = dwmSetWindowAttribute()) {
        const DWORD on = 1u;
        const DWORD off = 0u;
        setAttribute(hwnd, 13 /*DWMWA_CLOAK*/, &on, sizeof(on));
        setAttribute(hwnd, 13, &off, sizeof(off));
    }
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ::RedrawWindow(hwnd, nullptr, nullptr,
                   RDW_FRAME | RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
}

/// 每个 HWND 挂上去的窗口过程对应的原始过程，用来转发消息
QHash<quintptr, WNDPROC> &originalProcs()
{
    static QHash<quintptr, WNDPROC> map;
    return map;
}

/// 补画激活态标题栏期间的重入保护，避免 WM_NCACTIVATE(TRUE) 再绕回来
bool &repaintingCaption()
{
    static bool flag = false;
    return flag;
}

/// 主题色缓存：给 QMessageBox 之类的临时窗口按当前主题上色
bool &cachedDark()
{
    static bool dark = false;
    return dark;
}

QColor &cachedCaptionColor()
{
    static QColor color;
    return color;
}

QColor &cachedTextColor()
{
    static QColor color;
    return color;
}

void applyDwmAttributes(HWND hwnd, bool dark, const QColor &captionColor, const QColor &textColor);

/// 临时窗口（QMessageBox、没有显式上色的对话框）在显示时补上主题标题栏
class SecondaryChromeFilter : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() != QEvent::Show)
            return false;
        QWidget *widget = qobject_cast<QWidget *>(watched);
        if (widget == nullptr || !widget->isWindow())
            return false;
        const Qt::WindowType type = widget->windowType();
        if (type == Qt::Popup || type == Qt::ToolTip || type == Qt::SplashScreen
            || type == Qt::Desktop)
            return false;
        if (widget->windowFlags() & Qt::FramelessWindowHint)
            return false;
        applyDwmAttributes(reinterpret_cast<HWND>(widget->winId()), cachedDark(),
                           cachedCaptionColor(), cachedTextColor());
        return false;
    }
};

/// 窗口过程：失活时补画一次激活态标题栏，其它消息原样转发
LRESULT CALLBACK themedWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    WNDPROC original = originalProcs().value(reinterpret_cast<quintptr>(hwnd), nullptr);

    // 失活时部分 Windows 版本会按系统浅色重画标题栏，DWM 的深色属性拦不住，
    // 深色主题下打开模态对话框后主窗口标题栏会变成白底黑字。
    // 这里先让原过程处理（Qt 的激活状态、绘制逻辑照旧），再补发一次
    // WM_NCACTIVATE(TRUE) 让标题栏按激活态（主题深色）重画。
    if (msg == WM_NCACTIVATE && wParam == FALSE && original != nullptr && !repaintingCaption()) {
        const LRESULT result = ::CallWindowProcW(original, hwnd, msg, wParam, lParam);
        repaintingCaption() = true;
        ::SendMessageW(hwnd, WM_NCACTIVATE, TRUE, lParam);
        repaintingCaption() = false;
        return result;
    }
    if (original != nullptr)
        return ::CallWindowProcW(original, hwnd, msg, wParam, lParam);
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

/// 给窗口挂一次窗口过程，重复调用直接返回
void hookWindowProc(HWND hwnd)
{
    const quintptr key = reinterpret_cast<quintptr>(hwnd);
    if (originalProcs().contains(key))
        return;
    const WNDPROC original = reinterpret_cast<WNDPROC>(
        ::SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&themedWindowProc)));
    if (original != nullptr)
        originalProcs().insert(key, original);
}

/// 给所有窗口套用 DWM 深色/主题色属性（Win10 只有深色开关，Win11 还能指定颜色）
void applyDwmAttributes(HWND hwnd, bool dark, const QColor &captionColor, const QColor &textColor)
{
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

    hookWindowProc(hwnd);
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

    cachedDark() = dark;
    cachedCaptionColor() = captionColor;
    cachedTextColor() = textColor;

    applyDwmAttributes(hwnd, dark, captionColor, textColor);

    // QMessageBox 这类临时窗口没有显式调用 apply，显示时按当前主题补一次
    static bool filterInstalled = false;
    if (!filterInstalled && QCoreApplication::instance() != nullptr) {
        filterInstalled = true;
        QCoreApplication::instance()->installEventFilter(new SecondaryChromeFilter(
            QCoreApplication::instance()));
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
