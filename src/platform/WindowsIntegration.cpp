/// @file WindowsIntegration.cpp
/// @brief Windows 桌面外壳集成实现：注册表关联、媒体热键、任务栏按钮与最近文件。
#include "platform/WindowsIntegration.h"

#include "core/PlaybackController.h"
#include "settings/AppSettings.h"
#include "ui/MainWindow.h"
#include "util/Logging.h"

#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QImage>
#include <QMediaPlayer>
#include <QPainter>
#include <QPolygonF>
#include <QSettings>
#include <QTimer>

#ifdef Q_OS_WIN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x06010000
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shobjidl.h>
#endif

#include <QLoggingCategory>

#include <cstring>

Q_LOGGING_CATEGORY(lcWindowsIntegration, "mvp.windows")

namespace {

/// 常见音视频后缀。只注册“打开方式”，不接管系统默认播放器。
const QStringList &associationSuffixes()
{
    static const QStringList suffixes = {
        QStringLiteral("mp4"),  QStringLiteral("m4v"),  QStringLiteral("mkv"),
        QStringLiteral("mov"),  QStringLiteral("avi"),  QStringLiteral("flv"),
        QStringLiteral("webm"), QStringLiteral("ts"),   QStringLiteral("mpg"),
        QStringLiteral("mpeg"), QStringLiteral("wmv"),  QStringLiteral("mp3"),
        QStringLiteral("flac"), QStringLiteral("wav"),  QStringLiteral("m4a"),
        QStringLiteral("aac"),  QStringLiteral("ogg"),  QStringLiteral("opus"),
        QStringLiteral("wma"),
    };
    return suffixes;
}

#ifdef Q_OS_WIN
constexpr wchar_t kAppUserModelId[] = L"MusicVideoPlayer.App";
constexpr UINT kHotKeyBase = 0x4D50;
constexpr int kTaskbarPrev = 1;
constexpr int kTaskbarPlay = 2;
constexpr int kTaskbarNext = 3;

/// 是否已经存在本应用写入的关联项；用于避免默认关闭时每次启动都广播
/// SHCNE_ASSOCCHANGED，只在确有残留需要清理时才动注册表。
bool hasAssociationRegistration(QSettings &store)
{
    if (store.childGroups().contains(QStringLiteral("MusicVideoPlayer.Media")))
        return true;
    store.beginGroup(QStringLiteral("Applications"));
    const bool hasApplication =
        store.childGroups().contains(QStringLiteral("MusicVideoPlayer.exe"));
    store.endGroup();
    if (hasApplication)
        return true;
    // 崩溃可能只留下后缀里的 OpenWithProgids 值，也要能被关闭开关清掉。
    for (const QString &suffix : associationSuffixes()) {
        if (store.contains(QStringLiteral(".") + suffix
                           + QStringLiteral("/OpenWithProgids/MusicVideoPlayer.Media"))) {
            return true;
        }
    }
    return false;
}

enum class TaskbarIcon {
    Previous,
    Play,
    Pause,
    Next,
};

/// 生成 32×32 透明底按钮图标；任务栏会按当前 DPI 缩放。
QImage taskbarIconImage(TaskbarIcon kind)
{
    QImage image(32, 32, QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(244, 248, 255));

    auto triangle = [&painter](qreal left, qreal top, qreal width, qreal height,
                               bool pointsRight) {
        QPolygonF polygon;
        if (pointsRight) {
            polygon << QPointF(left, top) << QPointF(left, top + height)
                    << QPointF(left + width, top + height / 2.0);
        } else {
            polygon << QPointF(left + width, top) << QPointF(left + width, top + height)
                    << QPointF(left, top + height / 2.0);
        }
        painter.drawPolygon(polygon);
    };

    switch (kind) {
    case TaskbarIcon::Previous:
        triangle(5.0, 8.0, 11.0, 16.0, false);
        triangle(15.0, 8.0, 11.0, 16.0, false);
        break;
    case TaskbarIcon::Play:
        triangle(11.0, 7.0, 13.0, 18.0, true);
        break;
    case TaskbarIcon::Pause:
        painter.drawRoundedRect(QRectF(10.0, 8.0, 4.5, 16.0), 1.2, 1.2);
        painter.drawRoundedRect(QRectF(18.0, 8.0, 4.5, 16.0), 1.2, 1.2);
        break;
    case TaskbarIcon::Next:
        triangle(6.0, 8.0, 11.0, 16.0, true);
        triangle(16.0, 8.0, 11.0, 16.0, true);
        break;
    }
    painter.end();
    return image;
}

/// 把 QImage 转成任务栏按钮需要的 HICON；调用方负责 DestroyIcon。
HICON createTaskbarIcon(TaskbarIcon kind)
{
    const QImage source = taskbarIconImage(kind).convertToFormat(QImage::Format_ARGB32);
    const int width = source.width();
    const int height = source.height();

    BITMAPV5HEADER header = {};
    header.bV5Size = sizeof(BITMAPV5HEADER);
    header.bV5Width = width;
    header.bV5Height = -height; // 负高度表示自上而下，便于逐行拷贝。
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5AlphaMask = 0xFF000000;
    header.bV5SizeImage = width * height * 4;

    HDC dc = ::GetDC(nullptr);
    void *bits = nullptr;
    HBITMAP color = ::CreateDIBSection(dc, reinterpret_cast<BITMAPINFO *>(&header),
                                       DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dc != nullptr)
        ::ReleaseDC(nullptr, dc);
    if (color == nullptr || bits == nullptr)
        return nullptr;

    for (int y = 0; y < height; ++y) {
        std::memcpy(static_cast<uchar *>(bits) + y * width * 4, source.constScanLine(y),
                    size_t(width) * 4);
    }

    // 掩码全 0，颜色位图的 alpha 通道决定实际透明区域。
    const int maskStride = ((width + 15) / 16) * 2;
    QByteArray maskBits(maskStride * height, 0);
    HBITMAP mask = ::CreateBitmap(width, height, 1, 1, maskBits.constData());

    ICONINFO info = {};
    info.fIcon = TRUE;
    info.hbmColor = color;
    info.hbmMask = mask;
    HICON icon = ::CreateIconIndirect(&info);

    ::DeleteObject(color);
    if (mask != nullptr)
        ::DeleteObject(mask);
    return icon;
}
#endif // Q_OS_WIN

} // namespace

struct WindowsIntegration::Private
{
    QPointer<QMainWindow> window;
    QPointer<PlaybackController> player;
    bool fileAssociations = false;
    bool globalMediaKeys = false;
    bool taskbarButtons = true;
    bool recentFiles = true;

#ifdef Q_OS_WIN
    HWND hwnd = nullptr;
    ITaskbarList3 *taskbar = nullptr;
    HICON icons[4] = {nullptr, nullptr, nullptr, nullptr};
    UINT taskbarCreatedMessage = 0;
    bool taskbarMessageSeen = false;
    bool taskbarButtonsAdded = false;
    bool taskbarInitFailed = false;
    bool taskbarHidden = false;
    bool hotkeysRegistered = false;
    bool associationsRegistered = false;
    bool associationsSynced = false;
    bool comInitialized = false;
    QString appId = QString::fromWCharArray(kAppUserModelId);
#endif
};

WindowsIntegration::WindowsIntegration(MainWindow *window, PlaybackController *player,
                                       QObject *parent)
    : QObject(parent)
    , d(new Private)
{
    d->window = window;
    d->player = player;
    // 任务栏消息可能在 QTimer(0) 之前到达，先用持久设置初始化开关，
    // 避免用户在设置里关掉按钮却仍看到一帧。
    d->fileAssociations = AppSettings::windowsFileAssociations();
    d->globalMediaKeys = AppSettings::windowsGlobalMediaKeys();
    d->taskbarButtons = AppSettings::windowsTaskbarButtons();
    d->recentFiles = AppSettings::windowsJumpListRecent();
#ifdef Q_OS_WIN
    const HRESULT comResult = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    d->comInitialized = SUCCEEDED(comResult);
    if (!d->comInitialized) {
        MVP_LOG_WARNING(lcWindowsIntegration)
            << "Windows 集成初始化 COM 失败，任务栏按钮与最近文件可能不可用："
            << Qt::hex << quint32(comResult);
    }
    d->taskbarCreatedMessage = ::RegisterWindowMessageW(L"TaskbarButtonCreated");
#endif

    if (d->window != nullptr)
        d->window->installEventFilter(this);
    if (qApp != nullptr)
        qApp->installNativeEventFilter(this);

    if (d->player != nullptr) {
        // 只刷新任务栏播放/暂停图标；不要整份 applySettings，否则每次状态变化
        // 都会重复读写注册表与注册热键。
        connect(d->player, &PlaybackController::playbackStateChanged, this,
                [this] {
#ifdef Q_OS_WIN
                    updateTaskbarPlayButton();
#endif
                });
    }

    // 构造时窗口可能还没显示，任务栏按钮等首帧 Show 后再挂。
    QTimer::singleShot(0, this, [this] { applySettings(); });
}

WindowsIntegration::~WindowsIntegration()
{
    if (qApp != nullptr)
        qApp->removeNativeEventFilter(this);
#ifdef Q_OS_WIN
    if (d->hotkeysRegistered && d->hwnd != nullptr) {
        for (UINT id = kHotKeyBase; id < kHotKeyBase + 4; ++id)
            ::UnregisterHotKey(d->hwnd, int(id));
        d->hotkeysRegistered = false;
    }
    // 文件关联是持久设置：退出时保留注册，只有用户关闭开关时才撤销，
    // 否则关掉程序后“打开方式”里就找不到本应用了。
    d->taskbarButtonsAdded = false;
    if (d->taskbar != nullptr) {
        d->taskbar->Release();
        d->taskbar = nullptr;
    }
    for (HICON &icon : d->icons) {
        if (icon != nullptr) {
            ::DestroyIcon(icon);
            icon = nullptr;
        }
    }
    if (d->comInitialized)
        ::CoUninitialize();
#endif
    delete d;
}

/// @brief 在 QApplication 构造前固定 AppUserModelID，跳转列表和任务栏才归到本应用。
void WindowsIntegration::setProcessAppUserModelId()
{
#ifdef Q_OS_WIN
    ::SetCurrentProcessExplicitAppUserModelID(kAppUserModelId);
#endif
}

/// @brief 读取开关并同步到系统；失败只降级，不影响主功能。
void WindowsIntegration::applySettings()
{
    d->fileAssociations = AppSettings::windowsFileAssociations();
    d->globalMediaKeys = AppSettings::windowsGlobalMediaKeys();
    d->taskbarButtons = AppSettings::windowsTaskbarButtons();
    d->recentFiles = AppSettings::windowsJumpListRecent();

#ifdef Q_OS_WIN
    if (d->window != nullptr && d->hwnd == nullptr && d->window->isVisible())
        d->hwnd = reinterpret_cast<HWND>(d->window->winId());

    // ---------------------------------------------------------- 文件关联
    if (!d->associationsSynced || d->fileAssociations != d->associationsRegistered) {
        QSettings store(QStringLiteral("HKEY_CURRENT_USER\\Software\\Classes"),
                        QSettings::NativeFormat);
        // 默认关闭且系统里没有本应用关联时直接跳过：不写注册表，也不广播
        // 关联变化，避免每次启动都让资源管理器刷新“打开方式”。
        if (!d->fileAssociations && !hasAssociationRegistration(store)) {
            d->associationsRegistered = false;
            d->associationsSynced = true;
        } else {
            const QString exe = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
            if (d->fileAssociations) {
                store.setValue(QStringLiteral("MusicVideoPlayer.Media/FriendlyName"),
                               QStringLiteral("MusicVideoPlayer 媒体文件"));
                store.setValue(QStringLiteral("MusicVideoPlayer.Media/DefaultIcon/."),
                               QStringLiteral("\"%1\",0").arg(exe));
                store.setValue(QStringLiteral("MusicVideoPlayer.Media/shell/open/command/."),
                               QStringLiteral("\"%1\" \"%2\"").arg(exe, QStringLiteral("%1")));
                for (const QString &suffix : associationSuffixes()) {
                    // 只加入 OpenWithProgids，交给用户在“打开方式”里选择，
                    // 不写 .ext 默认值，避免升级后抢占系统默认播放器。
                    store.setValue(QStringLiteral(".") + suffix
                                   + QStringLiteral("/OpenWithProgids/MusicVideoPlayer.Media"),
                                   QString());
                    store.setValue(
                        QStringLiteral("Applications/MusicVideoPlayer.exe/SupportedTypes/.")
                        + suffix, QString());
                }
                store.setValue(QStringLiteral("Applications/MusicVideoPlayer.exe/FriendlyName"),
                               QStringLiteral("MusicVideoPlayer"));
                store.setValue(
                    QStringLiteral("Applications/MusicVideoPlayer.exe/shell/open/command/."),
                    QStringLiteral("\"%1\" \"%2\"").arg(exe, QStringLiteral("%1")));
            } else {
                for (const QString &suffix : associationSuffixes())
                    store.remove(QStringLiteral(".") + suffix
                                 + QStringLiteral("/OpenWithProgids/MusicVideoPlayer.Media"));
                store.remove(QStringLiteral("MusicVideoPlayer.Media"));
                store.remove(QStringLiteral("Applications/MusicVideoPlayer.exe"));
            }
            store.sync();
            // 资源管理器缓存了“打开方式”菜单，注册表改完必须广播才会即时刷新。
            ::SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            if (store.status() != QSettings::NoError) {
                MVP_LOG_WARNING(lcWindowsIntegration)
                    << "写入文件关联失败，状态：" << int(store.status());
            } else {
                d->associationsRegistered = d->fileAssociations;
                d->associationsSynced = true;
                MVP_LOG_INFO(lcWindowsIntegration)
                    << (d->fileAssociations ? "已在打开方式中注册媒体后缀"
                                            : "已撤销打开方式注册")
                    << associationSuffixes().size() << "项";
            }
        }
    }

    // ---------------------------------------------------------- 全局媒体键
    if (d->globalMediaKeys != d->hotkeysRegistered && d->hwnd != nullptr) {
        if (d->globalMediaKeys) {
            struct HotKeyDef {
                UINT vk;
                const char *name;
            };
            static const HotKeyDef defs[] = {
                {VK_MEDIA_PLAY_PAUSE, "播放/暂停"},
                {VK_MEDIA_PREV_TRACK, "上一首"},
                {VK_MEDIA_NEXT_TRACK, "下一首"},
                {VK_MEDIA_STOP, "停止"},
            };
            int registered = 0;
            for (int i = 0; i < 4; ++i) {
                if (::RegisterHotKey(d->hwnd, int(kHotKeyBase) + i, 0, defs[i].vk))
                    ++registered;
                else
                    MVP_LOG_WARNING(lcWindowsIntegration)
                        << "注册全局媒体键失败（可能被其他播放器占用）：" << defs[i].name;
            }
            d->hotkeysRegistered = registered > 0;
            MVP_LOG_INFO(lcWindowsIntegration) << "全局媒体键注册" << registered << "/4";
        } else {
            for (UINT id = kHotKeyBase; id < kHotKeyBase + 4; ++id)
                ::UnregisterHotKey(d->hwnd, int(id));
            d->hotkeysRegistered = false;
            MVP_LOG_INFO(lcWindowsIntegration) << "已注销全局媒体键";
        }
    }

    // ---------------------------------------------------------- 任务栏按钮
    if (d->taskbarButtons) {
        if (!d->taskbarButtonsAdded)
            setupTaskbarButtons();
        else if (d->taskbarHidden)
            showTaskbarButtons();
    } else {
        hideTaskbarButtons();
    }

    // 最近文件开关只影响后续记录；关闭后不再向系统写入新条目。
    d->recentFiles = AppSettings::windowsJumpListRecent();
#endif
}

/// @brief 首次打开本地文件时写入系统最近使用；开关关闭则忽略。
void WindowsIntegration::noteRecentFiles(const QStringList &files)
{
    if (!d->recentFiles || files.isEmpty())
        return;
#ifdef Q_OS_WIN
    for (const QString &path : files) {
        if (path.isEmpty())
            continue;
        IShellItem *item = nullptr;
        const HRESULT createResult = ::SHCreateItemFromParsingName(
            reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()),
            nullptr, IID_IShellItem, reinterpret_cast<void **>(&item));
        if (FAILED(createResult) || item == nullptr) {
            MVP_LOG_WARNING(lcWindowsIntegration)
                << "写入最近文件失败：" << path << Qt::hex << quint32(createResult);
            continue;
        }
        SHARDAPPIDINFO info = {};
        info.psi = item;
        info.pszAppID = reinterpret_cast<LPCWSTR>(d->appId.utf16());
        ::SHAddToRecentDocs(SHARD_APPIDINFO, &info);
        item->Release();
    }
    MVP_LOG_INFO(lcWindowsIntegration) << "已把" << files.size() << "个本地文件写入最近使用";
#endif
}

#ifdef Q_OS_WIN
/// @brief 创建任务栏 COM 对象并挂三个缩略图按钮；必须等 TaskbarButtonCreated。
void WindowsIntegration::setupTaskbarButtons()
{
    if (d->hwnd == nullptr || d->taskbarButtonsAdded || d->taskbarButtons == false)
        return;
    if (!d->taskbarMessageSeen) {
        // 消息还没到就调用 ThumbBarAddButtons 通常返回 E_FAIL；等消息再挂。
        return;
    }
    if (d->taskbar == nullptr) {
        HRESULT result = ::CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_ITaskbarList3,
                                            reinterpret_cast<void **>(&d->taskbar));
        if (FAILED(result) || d->taskbar == nullptr) {
            d->taskbarInitFailed = true;
            MVP_LOG_WARNING(lcWindowsIntegration)
                << "创建任务栏对象失败，缩略图按钮不可用：" << Qt::hex << quint32(result);
            return;
        }
        if (FAILED(d->taskbar->HrInit())) {
            d->taskbar->Release();
            d->taskbar = nullptr;
            d->taskbarInitFailed = true;
            MVP_LOG_WARNING(lcWindowsIntegration) << "初始化任务栏对象失败，缩略图按钮不可用";
            return;
        }
    }

    d->icons[0] = createTaskbarIcon(TaskbarIcon::Previous);
    d->icons[1] = createTaskbarIcon(TaskbarIcon::Play);
    d->icons[2] = createTaskbarIcon(TaskbarIcon::Pause);
    d->icons[3] = createTaskbarIcon(TaskbarIcon::Next);

    THUMBBUTTON buttons[3] = {};
    const int ids[3] = {kTaskbarPrev, kTaskbarPlay, kTaskbarNext};
    const HICON icons[3] = {d->icons[0], d->icons[1], d->icons[3]};
    const QString tips[3] = {tr("上一首"), tr("播放"), tr("下一首")};
    for (int i = 0; i < 3; ++i) {
        buttons[i].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
        buttons[i].iId = UINT(ids[i]);
        buttons[i].hIcon = icons[i];
        buttons[i].dwFlags = THBF_ENABLED;
        ::lstrcpynW(buttons[i].szTip,
                    reinterpret_cast<const wchar_t *>(tips[i].utf16()), 260);
    }
    const HRESULT result = d->taskbar->ThumbBarAddButtons(d->hwnd, 3, buttons);
    if (FAILED(result)) {
        MVP_LOG_WARNING(lcWindowsIntegration)
            << "添加任务栏缩略图按钮失败：" << Qt::hex << quint32(result);
        return;
    }
    d->taskbarButtonsAdded = true;
    d->taskbarHidden = false;
    updateTaskbarPlayButton();
    MVP_LOG_INFO(lcWindowsIntegration) << "任务栏缩略图按钮已添加";
}

/// @brief 按播放状态切换播放/暂停图标。
void WindowsIntegration::updateTaskbarPlayButton()
{
    if (d->taskbar == nullptr || !d->taskbarButtonsAdded || d->hwnd == nullptr)
        return;
    const bool playing = d->player != nullptr && d->player->mediaPlayer() != nullptr
        && d->player->mediaPlayer()->playbackState() == QMediaPlayer::PlayingState;
    THUMBBUTTON button = {};
    button.dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    button.iId = UINT(kTaskbarPlay);
    button.hIcon = d->icons[playing ? 2 : 1];
    button.dwFlags = THBF_ENABLED;
    const QString tip = playing ? tr("暂停") : tr("播放");
    ::lstrcpynW(button.szTip, reinterpret_cast<const wchar_t *>(tip.utf16()), 260);
    d->taskbar->ThumbBarUpdateButtons(d->hwnd, 1, &button);
}

/// @brief 关闭任务栏按钮开关时隐藏按钮，不移除 COM 对象，便于再次开启。
void WindowsIntegration::hideTaskbarButtons()
{
    if (d->taskbar == nullptr || !d->taskbarButtonsAdded || d->hwnd == nullptr || d->taskbarHidden)
        return;
    THUMBBUTTON buttons[3] = {};
    const int ids[3] = {kTaskbarPrev, kTaskbarPlay, kTaskbarNext};
    for (int i = 0; i < 3; ++i) {
        buttons[i].dwMask = THB_FLAGS;
        buttons[i].iId = UINT(ids[i]);
        buttons[i].dwFlags = THBF_HIDDEN;
    }
    d->taskbar->ThumbBarUpdateButtons(d->hwnd, 3, buttons);
    d->taskbarHidden = true;
}

/// @brief 重新打开任务栏按钮开关时恢复显示。
void WindowsIntegration::showTaskbarButtons()
{
    if (d->taskbar == nullptr || !d->taskbarButtonsAdded || d->hwnd == nullptr)
        return;
    THUMBBUTTON buttons[3] = {};
    const int ids[3] = {kTaskbarPrev, kTaskbarPlay, kTaskbarNext};
    for (int i = 0; i < 3; ++i) {
        buttons[i].dwMask = THB_FLAGS;
        buttons[i].iId = UINT(ids[i]);
        buttons[i].dwFlags = THBF_ENABLED;
    }
    d->taskbar->ThumbBarUpdateButtons(d->hwnd, 3, buttons);
    d->taskbarHidden = false;
    updateTaskbarPlayButton();
}

/// @brief 全局媒体键按下：交给播放器统一执行，窗口不必在前台。
void WindowsIntegration::handleHotKey(UINT id)
{
    if (d->player == nullptr)
        return;
    switch (int(id) - int(kHotKeyBase)) {
    case 0:
        d->player->togglePlayPause();
        break;
    case 1:
        d->player->previous();
        break;
    case 2:
        d->player->next();
        break;
    case 3:
        d->player->stop();
        break;
    default:
        break;
    }
}

/// @brief 任务栏缩略图按钮点击：与媒体键共用播放器入口。
void WindowsIntegration::handleTaskbarCommand(int id)
{
    if (d->player == nullptr)
        return;
    switch (id) {
    case kTaskbarPrev:
        d->player->previous();
        break;
    case kTaskbarPlay:
        d->player->togglePlayPause();
        updateTaskbarPlayButton();
        break;
    case kTaskbarNext:
        d->player->next();
        break;
    default:
        break;
    }
}
#endif

bool WindowsIntegration::eventFilter(QObject *watched, QEvent *event)
{
    if (d->window != nullptr && watched == d->window && event != nullptr
        && event->type() == QEvent::Show) {
#ifdef Q_OS_WIN
        d->hwnd = reinterpret_cast<HWND>(d->window->winId());
        // 窗口显示后任务栏消息可能已错过；QTimer 让出一次事件循环再挂。
        QTimer::singleShot(0, this, [this] { applySettings(); });
#endif
    }
    return QObject::eventFilter(watched, event);
}

#ifdef Q_OS_WIN
bool WindowsIntegration::nativeEventFilter(const QByteArray &eventType, void *message,
                                           qintptr *result)
{
    Q_UNUSED(result)
    if (eventType != QByteArrayLiteral("windows_generic_MSG")
        && eventType != QByteArrayLiteral("windows_dispatcher_MSG")) {
        return false;
    }
    MSG *msg = static_cast<MSG *>(message);
    if (msg == nullptr)
        return false;

    if (d->taskbarCreatedMessage != 0 && msg->message == d->taskbarCreatedMessage) {
        d->taskbarMessageSeen = true;
        if (d->taskbarButtons)
            setupTaskbarButtons();
        return false;
    }

    if (msg->message == WM_HOTKEY && d->hotkeysRegistered) {
        handleHotKey(UINT(msg->wParam));
        return true;
    }

    if (msg->message == WM_COMMAND && HIWORD(msg->wParam) == THBN_CLICKED
        && msg->hwnd == d->hwnd) {
        handleTaskbarCommand(int(LOWORD(msg->wParam)));
        return true;
    }
    return false;
}
#endif
