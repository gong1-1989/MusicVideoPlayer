/// @file MainWindow.h
/// @brief 主窗口声明：装配各控制器、承载播放列表/视觉区/控制条，并管理搜索窗与全屏。
#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include "core/PlaybackController.h"
#include "media/MediaItem.h"
#include "util/ScreenWakeGuard.h"

#include <QMainWindow>
#include <QStringList>
#include <QVector>

class PlaylistModel;
class PlaylistController;
class MarqueeDelegate;
class SearchCoordinator;
class SearchPanelController;
class SearchWindow;
class FullscreenController;
class PanelOverlayController;
class LyricsController;
class DownloadController;
class PlaybackUiController;
class SettingsController;
class WindowsIntegration;
class StatusPresenter;
class UpdateController;
class UpdateSession;
class SourceRegistry;
class HttpClient;
class MediaPageResolver;
class QCloseEvent;
class QEvent;
class QMoveEvent;
class QResizeEvent;
class QShowEvent;
class QFrame;
class QLabel;
class QVBoxLayout;
class MusicVisualWidget;
class HlsCacheCoordinator;
class QShortcut;
class QSplitter;

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

/// @brief 应用主窗口。
/// @note 本类只做装配与转发，播放、列表、搜索、下载、全屏等具体行为分别委托给
///       对应控制器；窗口自身负责几何约束、退出确认与快捷键分发。
class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    /// 启动参数或第二实例传来的本地文件：按后缀分到音乐/影视页并导入列表。
    void openLocalFiles(const QStringList &files);

protected:
    /// @brief 关闭前处理下载未完成、保存播放列表与设置。
    void closeEvent(QCloseEvent *event) override;
    /// @brief 窗口尺寸变化时重算自适应度量与面板定位。
    void resizeEvent(QResizeEvent *event) override;
    /// @brief 窗口移动时让顶层浮层跟随；子控件会随父窗移动，顶层窗不会。
    void moveEvent(QMoveEvent *event) override;
    /// @brief 拦截控制条/音量弹层等控件的事件，用于浮动与隐藏逻辑。
    bool eventFilter(QObject *watched, QEvent *event) override;
    /// @brief 首次显示后夹回屏幕可用区，并按需恢复上次几何。
    void showEvent(QShowEvent *event) override;
    /// @brief 最小化/恢复时同步释放或重新申请阻止熄屏。
    void changeEvent(QEvent *event) override;

private slots:
    void on_btn_fullscreen_clicked();
    void on_btn_settings_clicked();
    void on_btn_downloads_clicked();
    void on_btn_lines_clicked();

private:
    /// @brief 把当前主题的四项统一推给动感视图，避免多处各自拼字段。
    void applyStageTheme();
    /// @brief 按当前条目、播放状态和窗口可见性更新系统阻止熄屏请求。
    void updateScreenWakeState();
    /// @brief 连接播放器、列表、界面控件之间的信号槽。
    void setupConnections();
    /// 以下 12 个装配函数由构造函数按固定次序调用，调用次序就是依赖次序：
    /// 状态行 -> 侧栏分栏 -> 源注册表 -> 下载/HLS 缓存 -> 播放列表 -> 舞台视觉
    /// -> 主题外壳 -> 设置与更新 -> 恢复上次会话。改动顺序前先确认下游取用的
    /// 控件和成员已经就绪。
    void setupCoreUi();
    void setupSourceAndDownloadPipeline();
    void setupHlsCacheSignals();
    void setupSearchWindow();
    void setupDownloadSignals();
    void setupPlaylistController();
    void setupPanelsAndFullscreen();
    void setupTransportBar();
    void setupStageVisuals();
    void setupChromeAndTheme();
    void setupSettingsAndUpdate();
    void finishStartup();
    /// @brief 打开（或前置）独立搜索窗口。
    void showSearchWindow();
    /// @brief 打开诊断与日志面板；不阻塞播放，关闭后自动释放。
    void openDiagnostics();
    /// @brief 打开线路中心；优先当前页签选中条目，没有选中则用当前播放项。
    void openLineCenter();
    /// 依据 AppSettings/AppShortcuts 重建全部动态快捷键；设置变化后立即生效
    void rebuildShortcuts();
    /// @brief 按动作 ID 执行一次快捷键动作。
    void executeShortcutAction(const QString &actionId);
    /// @brief 把当前快捷键映射写进按钮/菜单的提示文本。
    void updateShortcutTooltips();
    /// @brief 播放搜索结果条目。
    /// @return 成功发起播放返回 true；失败时界面已给出提示。
    bool playSearchItem(const MediaItem &item);
    /// @brief 把搜索结果加入对应类型播放列表；多集剧整组传入一次写盘。
    void addSearchItemsToPlaylist(const QVector<MediaItem> &items, MediaType type);
    /// @brief 下载前先解析网页播放页，避免把 HTML 播放页当媒体文件下载。
    void startDownload(const MediaItem &item);
    /// @brief 整组下载：按顺序解析每一集的播放页后加入下载队列。
    void startDownloadCollection(const QVector<MediaItem> &items);
    /// @brief 处理整组下载队列中的下一条；全部完成后汇总状态。
    void continueDownloadCollection();
    /// @brief 清空播放相关界面（标题、进度、视觉区）。
    void clearPlaybackUi();
    /// 把左侧播放列表和右侧播放区装进可拖动的 QSplitter。
    /// .ui 里中心区是裸布局，这里把里面的控件搬到 QWidget 承载，
    /// 新建的中心布局同时交给 PanelOverlay/Fullscreen 使用。
    void setupSidebarSplitter();
    /// 首次显示布局稳定后恢复用户上次拖出的侧栏宽度。
    void applySavedSidebarWidth();
    /// 音量按钮改成右侧竖排悬浮条：slider_volume 是全局唯一音量入口
    void setupVolumePopup();
    /// @brief 在音量按钮上方弹出竖排滑块，并保持当前音量值。
    void showVolumePopup();
    /// 让控制条左右两列等宽，保证中间播放键组落在面板真正的中线
    void updateControlBarCentering();
    /// 左侧栏宽度、标签页高度和底部控制条高度随字体缩放动态调整
    void updateAdaptiveMetrics();
    /// 显示后把窗口夹回当前屏幕可用区；尺寸由窗口预设/用户拖动决定，不再按 150% 特判
    void clampToAvailableScreen();
    /// Qt 的 frameGeometry 不含 Windows 不可见缩放边框，最后用原生外框兜底
    void clampNativeFrameToWorkArea();

    Ui::MainWindow *ui;
    HttpClient *m_http;
    MediaPageResolver *m_pageResolver;
    SourceRegistry *m_registry;
    SearchCoordinator *m_coordinator;
    SearchPanelController *m_searchPanel = nullptr;
    SearchWindow *m_searchWindow = nullptr;
    FullscreenController *m_fullscreen = nullptr;
    PanelOverlayController *m_panels = nullptr;
    LyricsController *m_lyrics = nullptr;
    DownloadController *m_downloads = nullptr;
    PlaybackUiController *m_transport = nullptr;
    SettingsController *m_settings = nullptr;
    WindowsIntegration *m_windows = nullptr;
    UpdateSession *m_updateSession = nullptr;
    UpdateController *m_update = nullptr;
    PlaybackController *m_player;
    /// 影视播放期间向 Windows 申请阻止熄屏；随状态/最小化/退出自动升降。
    ScreenWakeGuard m_screenWake;
    PlaylistController *m_playlists = nullptr;
    /// 底部状态文字的优先级调度：错误 > 缓存/下载进度 > 操作通知 > 播放状态。
    StatusPresenter *m_status = nullptr;
    PlaylistModel *m_musicModel = nullptr;
    PlaylistModel *m_videoModel = nullptr;
    QFrame *m_volumePopup = nullptr;
    /// Qt::Popup 被按钮点击自动关闭后，clicked 会紧接着触发；用它避免刚关又重开。
    qint64 m_volumePopupHideMs = 0;
    QLabel *m_volumeLabel = nullptr;
    MusicVisualWidget *m_musicVisual = nullptr;
    /// 两个列表的跑马灯委托：切歌时同步“正在播放行”，用户点选别的行不影响它。
    MarqueeDelegate *m_musicMarquee = nullptr;
    MarqueeDelegate *m_videoMarquee = nullptr;
    HlsCacheCoordinator *m_hlsCache = nullptr;
    /// 左侧播放列表/右侧播放区的可拖动分隔条；见 setupSidebarSplitter()。
    QSplitter *m_sidebarSplitter = nullptr;
    /// 拆分后右侧中心区的新布局，承接原 layout_center 的全部控件。
    QVBoxLayout *m_centerLayout = nullptr;
    /// 布局稳定前读到的侧栏宽度，由 applySavedSidebarWidth() 消费。
    int m_pendingSidebarWidth = 0;
    QVector<QShortcut *> m_shortcuts;
    /// 快捷键快进当前按下的物理键码；QShortcut 只有 activated，没有释放事件，
    /// 主窗用应用级事件过滤器补收 KeyRelease，才能区分单击与长按。
    int m_forwardShortcutKey = 0;
    bool m_forwardShortcutDown = false;
    /// 刚刚从搜索窗口点播的条目身份；启动失败时用它弹一次明确的错误，
    /// 而不是搜索窗关掉后用户只看到“点了没反应”。
    QString m_pendingSearchPlayIdentity;
    /// 整组下载按顺序解析，避免一次向源站并发请求十几集播放页。
    /// 每个条目带整组共用的合集目录名：用户连续下载多部剧时，先后两批
    /// 合集不能因为共用一条队列而落到同一文件夹。
    struct DownloadBatchEntry
    {
        MediaItem item;
        QString collectionFolder;
    };
    QVector<DownloadBatchEntry> m_downloadBatchQueue;
    bool m_downloadBatchActive = false;
    int m_downloadBatchTotal = 0;
    int m_downloadBatchQueued = 0;
    int m_downloadBatchLocal = 0;
    int m_downloadBatchFailed = 0;
};

#endif // MAINWINDOW_H
