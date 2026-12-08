#ifndef APPSETTINGS_H
#define APPSETTINGS_H

#include "media/MediaItem.h"
#include "settings/WindowPreset.h"

#include <QByteArray>
#include <QSize>
#include <QString>
#include <QStringList>

/// 应用设置的唯一入口：所有可配置项的键名、默认值、取值范围都在这里，
/// 界面层不再直接拼 QSettings 的键名，也不再散落魔法数字。
namespace AppSettings {

// ---------------------------------------------------------------- 外观
QString themeId();                 ///< "dark" / "blue" / "light" / "pink"
void setThemeId(const QString &id);
/// 界面基础字号（px），默认 13，范围 9..20；ThemeManager 会把 QSS 里的
/// 11/12/13px 按相对差值同步调整，音乐动感视图也直接读取它。
int uiFontSizePx();
void setUiFontSizePx(int pixels);
/// 音乐动感视图的舞台配色序号（0..3）；与界面主题（ui/theme）互不影响。
int visualTheme();
void setVisualTheme(int index);
/// 舞台配色显示名，顺序与 MusicVisualWidget 里的色表一一对应。
QStringList visualThemeNames();

// ---------------------------------------------------------------- 窗口
QString windowPresetId();          ///< WindowPreset 的 id，含 "last"
void setWindowPresetId(const QString &id);
WindowPreset windowPreset();
QSize presetWindowSize(const QString &id);
QSize presetWindowSize(WindowPreset preset);
QByteArray savedGeometry();
void setSavedGeometry(const QByteArray &geometry);

// ---------------------------------------------------------------- 界面布局
/// 启动时是否自动收起左侧列表（收起后鼠标贴左边缘弹出）
bool sidebarAutoHide();
void setSidebarAutoHide(bool enabled);
/// 左侧播放列表在常显模式下用户拖出的宽度；0 表示还没有记录过。
/// 收起成贴边浮层时不使用该宽度，避免把浮层撑到半个窗口。
int sidebarWidth();
void setSidebarWidth(int width);
/// 启动时是否自动收起底部控制区（收起后鼠标贴底边弹出）
bool controlsAutoHide();
void setControlsAutoHide(bool enabled);

// ---------------------------------------------------------------- 播放
/// 上次退出时保存的播放音量，0..100；设置页不再单独提供默认音量入口。
int playbackVolume();
void setPlaybackVolume(int percent);
int playbackMode();                ///< 对应 PlaybackController::Mode
void setPlaybackMode(int mode);

/// 按音乐/影视分别记住用户选择的常驻播放倍速，范围 0.5..3.0。
/// 长按快进使用的临时 2× 不写入这里，切歌后不会被带成默认速度。
qreal playbackRate(MediaType type);
void setPlaybackRate(MediaType type, qreal rate);

/// 播放影视时向 Windows 申请阻止空闲熄屏/睡眠；默认开启。
/// 只影响本进程，不改系统电源计划；暂停、最小化和退出时自动释放。
bool preventDisplaySleepDuringVideo();
void setPreventDisplaySleepDuringVideo(bool enabled);

/// 上次退出时正在播放的条目，用于下次启动默认选中。
/// type 为 -1 表示没有记录；identity 是 mediaIdentity() 的结果，
/// 比行号稳定：列表重排或插入新条目后仍能找回原条目。
int lastPlayedItemType();
QString lastPlayedItemIdentity();
void setLastPlayedItem(int type, const QString &identity);
void clearLastPlayedItem();

// ---------------------------------------------------------------- 搜索
int searchLimit();                 ///< 单次搜索结果条数
void setSearchLimit(int limit);
/// 最近搜索词（最多 8 个，去重），用于空输入时展示历史
QStringList searchHistory();
void setSearchHistory(const QStringList &history);

/// 新增/更新搜索源时调用的外部解析器。命令与参数支持占位符
/// {site} {type} {mode}；解析器输出 JSON（成功给 source，失败给 error）。
QString sourceParserCommand();
void setSourceParserCommand(const QString &command);
QString sourceParserArguments();
void setSourceParserArguments(const QString &arguments);
int sourceParserTimeoutMs();
void setSourceParserTimeoutMs(int timeoutMs);

// ---------------------------------------------------------------- 下载
/// 同时下载任务数。0 表示智能推荐；1–10 表示用户固定路数。
/// 智能值由 CPU 核数与网络类型计算，HLS 单任务仍会额外开多路连接。
int downloadConcurrency();
void setDownloadConcurrency(int concurrency);

/// 单个下载任务允许落盘的最大体积（MB）。默认 8 GB，设置页可选 2/4/8/16 GB。
int downloadLimitMb();
void setDownloadLimitMb(int limitMb);

/// 全局下载限速（KB/s）。0 表示不限速；非 0 时所有下载任务共享该带宽。
int downloadSpeedLimitKBps();
void setDownloadSpeedLimitKBps(int limitKBps);

/// 默认下载根目录。默认是“下载/MusicVideoPlayer”；音乐、影视会分别落到
/// 根目录下的“音乐”“影视”子目录，设置页可以改成其他根目录。
QString downloadDir();
void setDownloadDir(const QString &dir);

/// 下载完成后是否删除该条目的播放缓存与歌词缓存。默认开启。
/// 歌词缓存与播放缓存一起清理，下载文件本身不受影响。
bool removePlaybackCacheAfterDownload();
void setRemovePlaybackCacheAfterDownload(bool enabled);

// ---------------------------------------------------------------- Windows 集成
/// 是否把本应用加入系统“打开方式”。只注册 OpenWithProgids，不抢占默认播放器。
bool windowsFileAssociations();
void setWindowsFileAssociations(bool enabled);
/// 是否注册全局媒体键（播放/暂停、上一首、下一首、停止）。默认关闭，避免与其他播放器冲突。
bool windowsGlobalMediaKeys();
void setWindowsGlobalMediaKeys(bool enabled);
/// 是否在任务栏缩略图显示上一首/播放/下一首按钮。默认开启。
bool windowsTaskbarButtons();
void setWindowsTaskbarButtons(bool enabled);
/// 是否把打开的本地文件写入系统最近使用，供任务栏跳转列表展示。默认开启。
bool windowsJumpListRecent();
void setWindowsJumpListRecent(bool enabled);

// ---------------------------------------------------------------- 更新
/// 官方清单地址只由构建配置决定，界面不能把它改成任意第三方，避免把
/// 更新包信任根交给用户输入。默认 GitHub Releases；可用 CMake 变量
/// MVP_UPDATE_OFFICIAL_MIRROR_URL 追加一个自有对象存储的官方备份地址。
QStringList updateOfficialManifestUrls();
/// 启动后是否自动检查更新，默认开启。
bool updateAutoCheck();
void setUpdateAutoCheck(bool enabled);
/// 用户选择“跳过此版本”后记录版本号；自动检查不再提示该版本。
QString updateSkippedVersion();
void setUpdateSkippedVersion(const QString &version);
QString updateChannel();

// ---------------------------------------------------------------- 快捷键
/// 快捷键按动作 id 保存。动作清单与默认值由 AppShortcuts 统一维护，
/// AppSettings 只负责键值落盘，避免界面层直接接触 QSettings。
QString shortcut(const QString &actionId);
bool hasShortcut(const QString &actionId);
void setShortcut(const QString &actionId, const QString &sequence);

// ---------------------------------------------------------------- 路径
QString lastDir();
void setLastDir(const QString &dir);

// ---------------------------------------------------------------- 播放列表
/// 播放列表以 JSON 文本持久化，空表示没有历史记录
QByteArray playlist(MediaType type);
void setPlaylist(MediaType type, const QByteArray &json);

/// 旧版把播放列表存在 QSettings；迁移到 Data/playlists.json 后只读一次并清掉旧键
bool playlistsMigrated();
void setPlaylistsMigrated(bool migrated);
void clearLegacyPlaylists();

} // namespace AppSettings

#endif // APPSETTINGS_H
