#ifndef PLAYLISTCONTROLLER_H
#define PLAYLISTCONTROLLER_H

#include "media/MediaItem.h"

#include <QModelIndex>
#include <QObject>
#include <QPoint>
#include <QStringList>
#include <QVector>

class PlaybackController;
class PlaylistModel;
class PlaylistTreeModel;
class QAbstractItemView;
class QEvent;
class QListView;
class QModelIndex;
class QTabWidget;
class QTreeView;

/// 播放列表面板依赖的控件：音乐仍是平铺列表，视频用树形列表展示“剧集折叠”。
struct PlaylistUi
{
    QListView *musicView = nullptr;
    QTreeView *videoView = nullptr;
    QTabWidget *tabs = nullptr;
};

/// 播放列表状态与持久化：模型、恢复/保存、本地文件导入、删除/清空、右键菜单。
/// 播放本身仍交给 PlaybackController；删除当前项后的进度/歌词清理通过信号交给窗口。
class PlaylistController : public QObject
{
    Q_OBJECT

public:
    PlaylistController(PlaybackController *player, const PlaylistUi &ui,
                       QObject *parent = nullptr);

    PlaylistModel *musicModel() const { return m_musicModel; }
    PlaylistModel *videoModel() const { return m_videoModel; }
    /// 视频页签的折叠树视图（音乐页仍是平铺列表）。
    QTreeView *videoView() const { return m_ui.videoView; }
    PlaylistModel *modelFor(MediaType type) const;

    PlaylistModel *activeModel() const;
    QAbstractItemView *activeView() const;
    /// 当前活动列表选中的真实源行；视频分组节点取第一集，未选中返回 -1。
    int activeSourceRow() const;
    /// 当前活动列表第一个选中条目；视频分组节点取第一集。
    /// @param sourceRow 非空时返回对应的扁平模型源行。
    /// @return 有选中项且行号有效时返回 true。
    bool selectedItem(MediaItem *item, int *sourceRow = nullptr) const;
    /// 按源行定位并选中：视频会展开所属剧集分组，保证当前播放项可见。
    void selectSourceRow(MediaType type, int row);
    /// 扁平模型源行到视图 index 的映射（视频会映射到折叠树里的子项）。
    /// @return 行号无效或该类型的列表不是播放器的当前列表时返回无效 index。
    QModelIndex indexForSourceRow(MediaType type, int row) const;
    /// 视图 index 到扁平模型源行的映射；视频分组节点返回第一集行号。
    int sourceRowForIndex(MediaType type, const QModelIndex &index) const;
    /// 视频折叠树的分组父节点；用于区分“单击展开/收起”和“双击播放单集”。
    bool isGroupIndex(MediaType type, const QModelIndex &index) const;

    void restore();
    /// 手动刷新：重新读取 Data/playlists.json 中当前类型的列表并替换模型。
    /// 优先保留正在播放条目的行号映射；未保存修改或临时试听条目会先确认丢弃。
    /// @return 读取成功并已应用刷新时返回 true；用户取消或文件读取被冻结时返回 false。
    bool refreshPlaylist(MediaType type);
    /// 测试用开关：关闭删除/清空前的模态确认；生产界面必须保持默认开启。
    void setDestructiveConfirmationEnabled(bool enabled) { m_confirmDestructive = enabled; }
    /// 退出前记录当前正在播放的列表条目，供下次启动默认选中。
    /// 只在播放的条目属于持久化播放列表时写入；搜索试听等临时条目不记录。
    void rememberPlayingItem();
    /// 启动恢复列表后调用：按上次记录的 mediaIdentity 找回条目并选中。
    /// 视频条目会展开所属剧集分组，保证选中行可见；找不到时保持原状。
    void restoreLastSelection();
    bool save();
    /// 用户主动保存（Ctrl+S 或右键“保存播放列表”）：没有修改时给出明确反馈
    bool saveNow();
    /// 上次保存失败后保留内存修改；这里重试写盘，成功才清除未保存标记
    bool retrySave();
    /// 主文件读不了且无法备份时为 true：此时任何保存都会覆盖原文件，必须禁止
    bool storageBlocked() const { return m_storageBlocked; }
    bool hasUnsavedChanges() const { return m_dirty; }
    void ensurePlaylist();
    /// 退出前把模型里全部临时条目的播放缓存与歌词缓存交给后台清理。
    /// 临时条目不会写入 playlists.json，退出后没有再次命中的可能；
    /// 不清理就会留下用户看不见的孤儿缓存。
    /// @return 已投递到后台的条目数；实际删除结果由后台回报，删不掉的
    ///         文件（句柄仍被占用）留给下次启动处理，不阻塞关窗。
    int cleanupPreviewCaches();

    /// 搜索结果试听：已存在则定位，不存在则临时加入内存模型（不立即持久化）
    void playItem(const MediaItem &item);
    /// 搜索结果加入指定列表（类型以参数为准，支持把视频加入音乐列表）
    void addSearchItem(const MediaItem &item, MediaType type);
    /// 整组加入：多集剧只写盘一次，最后汇总新增/更新/重复的集数。
    void addSearchItems(const QVector<MediaItem> &items, MediaType type);
    /// 临时试听整张歌单：未在音乐列表里的曲目按 previewOnly 追加，不写盘；
    /// 已保存的同 identity 曲目只刷新地址，不会被降级成临时条目。
    /// 新一轮试听会先移除上一轮临时条目，避免多张歌单的试听行堆在列表里。
    /// @param startPlayback true 时切换到音乐列表并从第一首起播；测试可传 false。
    /// @return 第一首曲目的音乐模型行号；没有可播放曲目时返回 -1。
    int previewPlaylist(const QVector<MediaItem> &items, bool startPlayback = true);
    /// 删除当前视图全部选中条目；视频分组节点会展开成整组。
    /// 一次批量删除只落盘一次，并统一清理对应播放/歌词缓存。
    void removeSelectedRows(MediaType type);
    /// 把当前视图选中条目提交下载；视频按剧集分组交给整组下载队列，
    /// 已是本地的条目跳过并汇总提示。missingOnly 只用于文案和显式入口，
    /// 两种模式都不会重复提交本地条目。
    void downloadSelectedItems(MediaType type, bool missingOnly = false);
    /// 本地文件导入：自动找同名 .lrc。
    /// @param collectionKey 非空时把这一批文件归入同一剧集分组；
    ///        单个文件导入保持为空，只有文件夹导入会传。
    /// @param collectionTitle 剧集分组标题，通常取文件夹名。
    void addLocalFiles(MediaType type, const QStringList &files,
                       const QString &collectionKey = QString(),
                       const QString &collectionTitle = QString());
    /// 导入一个本地影视文件夹：递归扫描、自然排序，并按文件夹折叠成一部剧。
    void addLocalFolder(MediaType type, const QString &folder);
    /// 下载完成后把列表里同一来源条目更新为本地文件；找不到则忽略
    bool updateDownloadedItem(const MediaItem &source, const QString &localPath);
    /// 弹出文件选择框并导入本地音乐/视频，目录记忆走 AppSettings
    void chooseLocalFiles(MediaType type);
    /// 弹出文件夹选择框并导入整部本地剧集，目录记忆走 AppSettings
    void chooseLocalFolder(MediaType type);
    /// 本地文件选择器的过滤器；独立成静态函数便于测试专用格式分组
    static QString localFileDialogFilter(MediaType type);

signals:
    void statusMessage(const QString &text);
    /// 列表读取/保存等不能自动消失的严重错误；由窗口按错误级别显示。
    void errorStatusMessage(const QString &text);
    /// 当前播放项被删除或列表被清空：窗口需要复位进度、时间与歌词
    void playbackInvalidated();
    /// 即将删除这些条目（行还没移除）。窗口据此先取消正在为它们跑的
    /// HLS 缓存构建，否则构建器会继续往即将被删的目录写分片，删完留下
    /// 残缺/孤儿目录，下次续传还可能花屏。
    void itemsRemoving(const QVector<MediaItem> &items);
    /// 用户在右键菜单要求把网络/试听条目下载到本地；由窗口转交 DownloadController
    void downloadRequested(const MediaItem &item);
    /// 剧集分组右键“下载全集到本地”：整组条目交给窗口顺序加入下载队列
    void downloadCollectionRequested(const QVector<MediaItem> &items);

protected:
    /// 视频树：单击剧头正文切换展开/收起；左侧箭头仍交给 QTreeView 原生处理。
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void bindView(QAbstractItemView *view, PlaylistModel *model, MediaType type);
    /// 源行到视图 index 的无条件映射（不看播放器当前列表），供选中/恢复使用。
    QModelIndex viewIndexFor(MediaType type, int row) const;
    /// 文件夹导入扫描：只收允许的本地后缀和播放器专用后缀（后者仍由
    /// addLocalFiles 统一拦截提示），并按数字感知的自然顺序排序。
    QStringList localFolderFiles(MediaType type, const QString &folder) const;
    /// 影视列表拖拽：只接受本列表的私有 MIME，按投影后的目标行算新顺序。
    bool handleVideoDragEvent(QTreeView *view, QEvent *event);
    /// 音乐列表演手工拖拽：按下记忆起点，越过拖拽阈值后接管，释放时按插入点重排。
    /// @param pos 视口坐标。
    void beginMusicDrag(const QPoint &pos);
    /// 更新插入位置与指示线，并在贴近上下边缘时自动滚动。
    void updateMusicDrag(const QPoint &pos);
    /// 结束手工拖拽：commit 为 true 时按最后插入点重排，否则只清状态。
    bool finishMusicDrag(const QPoint &pos, bool commit);
    /// 视口坐标换算成“插到第几行之前”（模型坐标，rowCount 表示追加到末尾）。
    int musicInsertBeforeAt(const QPoint &pos) const;
    /// 插入位置指示线（viewport 子控件，惰性创建）。
    QWidget *musicDropLine();
    /// 当前视图选中的真实源行；视频分组节点展开为整组，子节点只取自身。
    QVector<int> selectedSourceRows(MediaType type, QStringList *groupKeys = nullptr) const;
    /// 拖拽影视条目时以“整部剧”为单位：选中任意一集即移动所属分组，
    /// 防止只移动一集后分组在树里拆开或整组跳到别处。
    QVector<int> videoRowsForDrag(const QVector<int> &selectedRows,
                                  QStringList *groupKeys) const;
    /// 把音乐选中行移动到 insertBefore（移动前模型坐标）之前。
    bool reorderMusicSelection(const QVector<int> &rows, int insertBefore);
    /// 把视频选中分组/散条目移动到目标分组之前或之后。
    bool reorderVideoSelection(const QVector<int> &rows, const QStringList &groupKeys,
                               int targetRow, bool after);
    /// 重排后按条目身份恢复选中；影视分组按 key 重新定位。
    void restoreSelection(MediaType type, const QVector<MediaItem> &items,
                          const QStringList &groupKeys);
    /// 批量删除一组源行，只落盘一次。
    void removeRowsBatch(MediaType type, QVector<int> rows);
    /// 丢弃当前列表里的全部临时条目：不弹确认、不写盘，同步清理播放缓存。
    /// 只用于“临时试听整张歌单”替换上一轮试听行，不能用于用户主动删除。
    void discardPreviewRows(MediaType type);
    void clearPlaylist(MediaType type);
    void showContextMenu(MediaType type, QAbstractItemView *view, PlaylistModel *model,
                         const QPoint &pos);
    void playRow(MediaType type, int row);
    /// 把搜索结果试听行提升为永久条目并立即写回列表
    bool promotePreviewRow(MediaType type, int row);
    /// 进度写回是高频事件：合并到 300ms 后一次落盘，退出时由窗口再同步 flush。
    void scheduleSave();
    void setDirty(bool dirty);
    void refreshTabTitles();
    /// 删除条目时清理其播放缓存。正在播放的文件可能仍被播放器占用，
    /// 删除与重试交给 CacheIoService 的后台线程，界面线程不再等待。
    void removeCacheAfterPlayback(const MediaItem &item);

    PlaybackController *m_player = nullptr;
    PlaylistUi m_ui;
    PlaylistModel *m_musicModel = nullptr;
    PlaylistModel *m_videoModel = nullptr;
    /// 视频页签的折叠树：只做展示，真实数据/播放行号仍以 m_videoModel 为准。
    PlaylistTreeModel *m_videoTreeModel = nullptr;
    QString m_musicTabTitle;
    QString m_videoTabTitle;
    /// 保存失败后界面仍保留修改；页签加 * 并在右键菜单提供重试
    bool m_dirty = false;
    /// 删除条目/清空列表前是否弹模态确认；测试可关闭，生产默认开启。
    bool m_confirmDestructive = true;
    /// 读取失败且无法备份原文件：保存被冻结，避免空模型覆盖
    bool m_storageBlocked = false;
    /// 递增后让更早排队的防抖保存失效，避免一次操作重复写盘。
    int m_saveGeneration = 0;
    /// 单击剧头的按下状态：只有同一分组、未拖动才切换。
    QString m_pressedGroupKey;
    QPoint m_pressedGroupPos;
    /// 双击时第一次单击已经切换过；忽略双击产生的第二次释放，避免来回抵消。
    bool m_skipGroupRelease = false;
    /// 拖拽进入时保存的源行：Drop 发生在同一视图内，但菜单/下载回调
    /// 可能已在拖拽过程中改动模型，使用进入时快照并在重排前重新校验。
    QVector<int> m_videoDragRows;
    QStringList m_videoDragGroupKeys;
    /// 音乐列表手工拖拽状态：按下位置、按下行、按下前的选区与被拖动的源行。
    QModelIndex m_musicPressIndex;
    QPoint m_musicPressPos;
    QVector<int> m_musicPressRows;
    QVector<int> m_musicDragRows;
    bool m_musicDragging = false;
    QWidget *m_musicDropLine = nullptr;
};

#endif // PLAYLISTCONTROLLER_H
