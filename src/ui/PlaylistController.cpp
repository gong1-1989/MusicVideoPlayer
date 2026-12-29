/// @file PlaylistController.cpp
/// @brief 音乐/视频两个播放列表的恢复、保存、导入、增删与右键菜单。
#include "ui/PlaylistController.h"
#include "util/Logging.h"
#include "util/MediaExtensions.h"

#include "cache/CacheIoService.h"
#include "core/PlaybackController.h"
#include "core/PlaylistModel.h"
#include "core/PlaylistStore.h"
#include "core/PlaylistTreeModel.h"
#include "settings/AppSettings.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCollator>
#include <QDir>
#include <QDirIterator>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHash>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QKeySequence>
#include <QKeyEvent>
#include <QListView>
#include <QLoggingCategory>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QModelIndex>
#include <QMouseEvent>
#include <QPalette>
#include <QPoint>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QTabWidget>
#include <QTimer>
#include <QTreeView>
#include <QVector>

#include <algorithm>
#include <utility>
#include <QWidget>

Q_LOGGING_CATEGORY(lcPlaylist, "mvp.playlist")

namespace {

/// 旧版 QSettings 里的播放列表是 JSON 数组，迁移时逐条校验
QVector<MediaItem> playlistFromJson(const QByteArray &payload)
{
    QVector<MediaItem> items;
    if (payload.isEmpty())
        return items;

    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &error);
    if (error.error != QJsonParseError::NoError || !doc.isArray())
        return items;

    const QJsonArray array = doc.array();
    items.reserve(array.size());
    for (const QJsonValue &value : array) {
        if (!value.isObject())
            continue;
        const MediaItem item = mediaItemFromJson(value.toObject());
        if (item.isValid())
            items.append(item);
    }
    return items;
}

/// 试听条目只活在当前模型里。无论从哪个保存入口触发，落盘前都统一剔除，
/// 避免“点开听一下”在关闭程序或下一次增删时被顺手写成永久列表。
QVector<MediaItem> persistentItems(const QVector<MediaItem> &items)
{
    QVector<MediaItem> result;
    result.reserve(items.size());
    for (const MediaItem &item : items) {
        if (!item.previewOnly)
            result.append(item);
    }
    return result;
}

/// 各视频客户端把离线缓存封装成自己的私有格式，普通播放器无法直接解出正片。
/// 这里只负责识别和提示，不尝试解码或绕过平台保护。
const QStringList &proprietaryVideoSuffixes()
{
    static const QStringList suffixes = {
        QStringLiteral("bhd"),   // 暴风影音
        QStringLiteral("xv"),    // 迅雷影音 / 迅雷看看缓存
        QStringLiteral("xlmv"),  // 迅雷商城
        QStringLiteral("kux"),   // 优酷
        QStringLiteral("qsv"),   // 爱奇艺
        QStringLiteral("qlv"),   // 腾讯视频
        QStringLiteral("ifox"),  // 搜狐影音
        QStringLiteral("qmv"),   // 快播
        QStringLiteral("mgcf"),  // 芒果TV
        QStringLiteral("letv"),  // 乐视视频
        QStringLiteral("bdv"),   // 百度视频
    };
    return suffixes;
}

QString proprietaryPlayerForSuffix(const QString &suffix)
{
    static const QHash<QString, QString> players = {
        {QStringLiteral("bhd"), QStringLiteral("暴风影音")},
        {QStringLiteral("xv"), QStringLiteral("迅雷影音")},
        {QStringLiteral("xlmv"), QStringLiteral("迅雷影音")},
        {QStringLiteral("kux"), QStringLiteral("优酷")},
        {QStringLiteral("qsv"), QStringLiteral("爱奇艺")},
        {QStringLiteral("qlv"), QStringLiteral("腾讯视频")},
        {QStringLiteral("ifox"), QStringLiteral("搜狐影音")},
        {QStringLiteral("qmv"), QStringLiteral("快播")},
        {QStringLiteral("mgcf"), QStringLiteral("芒果TV")},
        {QStringLiteral("letv"), QStringLiteral("乐视视频")},
        {QStringLiteral("bdv"), QStringLiteral("百度视频")},
    };
    return players.value(suffix.toLower());
}

QString suffixFilterPatterns(const QStringList &suffixes)
{
    QStringList patterns;
    patterns.reserve(suffixes.size());
    for (const QString &suffix : suffixes)
        patterns.append(QStringLiteral("*.") + suffix);
    return patterns.join(QLatin1Char(' '));
}

QString proprietaryVideoFilterPatterns()
{
    return suffixFilterPatterns(proprietaryVideoSuffixes());
}

/// 文件选择框与目录扫描共用同一份后缀表，避免“对话框里看得到、
/// 选文件夹时却扫不到”的不一致。
const QStringList &localMusicSuffixes()
{
    static const QStringList suffixes = {
        QStringLiteral("mp3"),  QStringLiteral("flac"), QStringLiteral("wav"),
        QStringLiteral("m4a"),  QStringLiteral("m4b"),  QStringLiteral("aac"),
        QStringLiteral("ogg"),  QStringLiteral("opus"), QStringLiteral("wma"),
        QStringLiteral("ape"),  QStringLiteral("aiff"), QStringLiteral("aif"),
        QStringLiteral("amr"),  QStringLiteral("ac3"),  QStringLiteral("mka"),
        QStringLiteral("caf"),  QStringLiteral("wv"),
    };
    return suffixes;
}

const QStringList &localVideoSuffixes()
{
    static const QStringList suffixes = {
        QStringLiteral("mp4"),  QStringLiteral("m4v"),  QStringLiteral("mkv"),
        QStringLiteral("avi"),  QStringLiteral("mov"),  QStringLiteral("flv"),
        QStringLiteral("wmv"),  QStringLiteral("webm"), QStringLiteral("ts"),
        QStringLiteral("m2ts"), QStringLiteral("mts"),  QStringLiteral("mpg"),
        QStringLiteral("mpeg"), QStringLiteral("3gp"),  QStringLiteral("3g2"),
        QStringLiteral("ogv"),  QStringLiteral("rmvb"), QStringLiteral("rm"),
        QStringLiteral("vob"),  QStringLiteral("asf"),  QStringLiteral("divx"),
        QStringLiteral("f4v"),  QStringLiteral("m2v"),
    };
    return suffixes;
}

/// 播放列表分组标题：优先用源解析给出的基础剧名；旧条目没有该字段时
/// 从“XXX（共 N 集）”里去掉计数后缀，避免折叠后重复显示两遍集数。
QString collectionTitleFor(const MediaItem &item)
{
    QString title = item.collectionTitle.trimmed();
    if (title.isEmpty())
        title = item.title;
    static const QRegularExpression count(
        QStringLiteral("\\s*[（(]\\s*共\\s*\\d+\\s*集\\s*[）)]\\s*$"));
    title.remove(count);
    return title.trimmed();
}

} // namespace

PlaylistController::PlaylistController(PlaybackController *player, const PlaylistUi &ui,
                                       QObject *parent)
    : QObject(parent)
    , m_player(player)
    , m_ui(ui)
    , m_musicModel(new PlaylistModel(this))
    , m_videoModel(new PlaylistModel(this))
{
    Q_ASSERT(m_player != nullptr);
    Q_ASSERT(m_ui.musicView != nullptr);
    Q_ASSERT(m_ui.videoView != nullptr);
    Q_ASSERT(m_ui.tabs != nullptr);

    // 缓存删除现在跑在后台线程：成功不回界面，失败要留一条日志说明
    // 句柄可能仍被播放器占用，否则用户只会看到“缓存没清掉”。
    connect(CacheIoService::instance(), &CacheIoService::removalFinished, this,
            [](const QString &requestId, bool ok, const QString &detail) {
                if (!ok && requestId.startsWith(QStringLiteral("playlist:"))) {
                    MVP_LOG_WARNING(lcPlaylist)
                        << "播放缓存多次重试删除失败，文件句柄可能仍被占用："
                        << requestId.mid(9) << detail;
                }
            });

    m_ui.musicView->setModel(m_musicModel);
    // 视频模型保持扁平：播放、自动下一集、进度保存都按真实集行号工作；
    // 树模型只在其上折叠展示，不改变底层行号。
    m_videoTreeModel = new PlaylistTreeModel(m_videoModel, this);
    m_ui.videoView->setModel(m_videoTreeModel);
    // QTreeView 默认会保留一列表头；播放列表只有一列、不需要表头，
    // 显式隐藏可避免深色主题下顶部留出一条白色表头带。
    m_ui.videoView->setHeaderHidden(true);
    m_ui.videoView->header()->setVisible(false);
    m_ui.videoView->setRootIsDecorated(false);
    m_ui.videoView->setItemsExpandable(true);
    m_ui.videoView->setExpandsOnDoubleClick(false);
    m_ui.videoView->setUniformRowHeights(true);
    // 完全关闭左侧分支区：QTreeView 会先用 QPalette::Base/Highlight 填充那 18px，
    // 在浅色主题下表现为白色占位块。缩进设为 0 后不再有分支区，
    // 折叠箭头由 VideoTreeView 改画在行内 padding-left 预留的空白里。
    m_ui.videoView->setIndentation(0);
    m_ui.videoView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_ui.videoView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_ui.musicView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_ui.musicView->setSelectionBehavior(QAbstractItemView::SelectRows);
    // 影视列表继续用 Qt 原生拖放；音乐列表改成手工拖拽（见 eventFilter）。
    // 原因：原生拖放要跨系统拖放会话（Windows 上是 OLE），而播放列表面板被做成
    // 带透明底的无激活顶层工具窗，实机里拖动音乐行时系统侧不派发 DragEnter，
    // 拖到一半整条链路就断掉，表现为“条目拖不动”。改用按下-移动-释放自己算
    // 插入点后不再依赖系统会话，行为确定且可以在离屏测试里逐事件复现。
    // 影视行保留原生拖放：分组折叠树的目标语义（整部剧）已经按这套事件实现。
    // 两者都不使用 InternalMove：QAbstractItemView 在 InternalMove 下会在拖拽
    // 结束后自行删除源行，和这里的“先重排、再统一保存”重复。
    m_ui.videoView->setDragEnabled(true);
    m_ui.videoView->setAcceptDrops(true);
    m_ui.videoView->setDragDropMode(QAbstractItemView::DragDrop);
    m_ui.videoView->setDefaultDropAction(Qt::MoveAction);
    m_ui.videoView->setDropIndicatorShown(true);
    m_ui.videoView->setDragDropOverwriteMode(false);
    m_ui.musicView->setDragEnabled(false);
    m_ui.musicView->setAcceptDrops(false);
    m_ui.musicView->setDragDropMode(QAbstractItemView::NoDragDrop);
    // 剧头单击展开/收起需要看到整行点击位置；箭头点击仍由 QTreeView 原生处理。
    m_ui.videoView->viewport()->installEventFilter(this);
    m_ui.musicView->viewport()->installEventFilter(this);
    // 键盘事件（Esc 取消拖拽）落在视图本身，不在 viewport 上。
    m_ui.musicView->installEventFilter(this);
    m_musicTabTitle = m_ui.tabs->tabText(0);
    m_videoTabTitle = m_ui.tabs->tabText(1);

    bindView(m_ui.musicView, m_musicModel, MediaType::Music);
    bindView(m_ui.videoView, m_videoModel, MediaType::Video);

    // 树模型重建会丢失 QTreeView 的展开态；按用户此前展开的分组重新展开。
    connect(m_videoTreeModel, &PlaylistTreeModel::structureRebuilt, this, [this] {
        for (const QString &key : m_videoTreeModel->expandedGroupKeys()) {
            const QModelIndex group = m_videoTreeModel->indexForGroup(key);
            if (group.isValid())
                m_ui.videoView->setExpanded(group, true);
        }
    });
    connect(m_ui.videoView, &QTreeView::expanded, this, [this](const QModelIndex &index) {
        m_videoTreeModel->setGroupExpanded(index.data(PlaylistTreeModel::GroupKeyRole).toString(),
                                           true);
    });
    connect(m_ui.videoView, &QTreeView::collapsed, this, [this](const QModelIndex &index) {
        m_videoTreeModel->setGroupExpanded(index.data(PlaylistTreeModel::GroupKeyRole).toString(),
                                           false);
    });

    // 视频进度已经写进列表条目；停止/切歌/退出会触发，但连续切歌时
    // 没必要每首都整份落盘，合并到 300ms 后保存一次。退出路径仍同步 save()。
    connect(m_player, &PlaybackController::currentItemPositionUpdated, this, [this](int) {
        if (m_player->playlist() == m_musicModel || m_player->playlist() == m_videoModel)
            scheduleSave();
    });
}

PlaylistModel *PlaylistController::modelFor(MediaType type) const
{
    return type == MediaType::Video ? m_videoModel : m_musicModel;
}

PlaylistModel *PlaylistController::activeModel() const
{
    return m_ui.tabs->currentIndex() == 1 ? m_videoModel : m_musicModel;
}

QAbstractItemView *PlaylistController::activeView() const
{
    return m_ui.tabs->currentIndex() == 1 ? static_cast<QAbstractItemView *>(m_ui.videoView)
                                         : static_cast<QAbstractItemView *>(m_ui.musicView);
}

int PlaylistController::activeSourceRow() const
{
    QAbstractItemView *view = activeView();
    if (view == nullptr)
        return -1;
    const QModelIndex current = view->currentIndex();
    if (!current.isValid())
        return -1;
    return sourceRowForIndex(m_ui.tabs->currentIndex() == 1 ? MediaType::Video : MediaType::Music,
                             current);
}

bool PlaylistController::selectedItem(MediaItem *item, int *sourceRow) const
{
    if (item == nullptr)
        return false;
    QAbstractItemView *view = activeView();
    if (view == nullptr || view->selectionModel() == nullptr)
        return false;

    const MediaType type =
        m_ui.tabs->currentIndex() == 1 ? MediaType::Video : MediaType::Music;
    const QModelIndexList selected = view->selectionModel()->selectedRows();
    const QModelIndex index = selected.isEmpty() ? view->currentIndex() : selected.first();
    if (!index.isValid())
        return false;

    const int row = sourceRowForIndex(type, index);
    if (row < 0)
        return false;
    PlaylistModel *model = modelFor(type);
    if (model == nullptr || row >= model->rowCount())
        return false;

    *item = model->itemAt(row);
    if (sourceRow != nullptr)
        *sourceRow = row;
    return true;
}

void PlaylistController::selectSourceRow(MediaType type, int row)
{
    const QModelIndex index = viewIndexFor(type, row);
    if (!index.isValid())
        return;
    if (type == MediaType::Music) {
        m_ui.musicView->setCurrentIndex(index);
        m_ui.musicView->scrollTo(index, QAbstractItemView::EnsureVisible);
        return;
    }

    // 当前播放的集数必须可见：如果它被折叠在剧头下，先展开父节点。
    if (index.parent().isValid())
        m_ui.videoView->expand(index.parent());
    m_ui.videoView->setCurrentIndex(index);
    m_ui.videoView->scrollTo(index, QAbstractItemView::EnsureVisible);
}

/// @brief 源行到视图 index 的无条件映射。
QModelIndex PlaylistController::viewIndexFor(MediaType type, int row) const
{
    PlaylistModel *model = type == MediaType::Video ? m_videoModel : m_musicModel;
    if (model == nullptr || row < 0 || row >= model->size())
        return QModelIndex();
    if (type == MediaType::Video && m_videoTreeModel != nullptr)
        return m_videoTreeModel->indexForSourceRow(row);
    return model->index(row);
}

/// @brief 扁平模型源行到视图 index 的映射，仅在该列表正在播放时有效。
/// @note 搜索结果试听/临时列表的行号套到播放列表上会指向无关条目，
///       之前正是这样把“播放行”算到别的行甚至直接清空当前行。
QModelIndex PlaylistController::indexForSourceRow(MediaType type, int row) const
{
    PlaylistModel *model = type == MediaType::Video ? m_videoModel : m_musicModel;
    if (model == nullptr || m_player == nullptr || m_player->playlist() != model)
        return QModelIndex();
    return viewIndexFor(type, row);
}

/// @brief 从 Data/playlists.json 恢复两个列表，并按需迁移旧版 QSettings 数据。
/// @note 读取被冻结（storageBlocked）时不迁移、不回写，只提示用户修复原文件；
///       成功从备份恢复的内容会标记为未保存，退出前写回主文件。
///       恢复后会去重，去重结果变化时立即回写，避免下次启动又“变多”。
void PlaylistController::restore()
{
    const PlaylistStore::LoadResult loadResult = PlaylistStore::loadAll();
    QVector<MediaItem> music = loadResult.music;
    QVector<MediaItem> video = loadResult.video;
    m_storageBlocked = loadResult.storageBlocked;
    bool resetToEmpty = false;

    if (m_storageBlocked) {
        MVP_LOG_ERROR(lcPlaylist) << "播放列表未能安全读取，禁止保存：" << loadResult.message;
        // 损坏文件已被改名备份时不能再提示“原文件未被覆盖”；否则用户会去
        // 原路径找一个已经不存在的文件。
        const QString detail = loadResult.corruptBackupPath.isEmpty()
            ? tr("\n\n当前列表为空，原文件未被覆盖。请退出程序，检查或恢复 "
                 "Data/playlists.json 后重启。")
            : tr("\n\n当前列表为空，原文件已备份为 %1。请检查备份后重启。")
                  .arg(loadResult.corruptBackupPath);
        QMessageBox box(m_ui.tabs);
        box.setIcon(QMessageBox::Critical);
        box.setWindowTitle(tr("播放列表未加载"));
        box.setText(loadResult.message + detail);
        QPushButton *readOnlyButton =
            box.addButton(tr("保持只读，稍后手动处理"), QMessageBox::RejectRole);
        QPushButton *resetButton = nullptr;
        // 只有“内容损坏且备份成功”才给破坏性出口；占用/权限/超限下
        // 原文件仍可能是有效数据，不能引导用户清空。
        if (loadResult.canResetAfterCorruption)
            resetButton = box.addButton(tr("备份损坏文件并新建空列表"),
                                        QMessageBox::DestructiveRole);
        box.setDefaultButton(readOnlyButton);
        box.exec();

        if (resetButton != nullptr && box.clickedButton() == resetButton) {
            QString backups;
            if (PlaylistStore::resetAfterCorruption(&backups)) {
                m_storageBlocked = false;
                music.clear();
                video.clear();
                resetToEmpty = true;
                emit statusMessage(
                    backups.isEmpty()
                        ? tr("已新建空播放列表")
                        : tr("已新建空播放列表；损坏文件已备份：%1").arg(backups));
            } else {
                QMessageBox::warning(
                    m_ui.tabs, tr("无法新建空列表"),
                    tr("损坏文件无法改名备份，或空列表写入失败；为避免覆盖，"
                       "当前仍禁止保存。请检查 Data 目录权限后重试。"));
            }
        }
    } else if (!loadResult.message.isEmpty()) {
        if (loadResult.storageBlocked)
            emit errorStatusMessage(loadResult.message);
        else
            emit statusMessage(loadResult.message);
    }

    // 从成功快照恢复的内容需要写回主文件，因此在退出前标记为未保存。
    if (loadResult.recoveredFromBackup && !resetToEmpty)
        setDirty(true);

    // 只迁移一次：旧版 QSettings 里的列表写入 Data/playlists.json 后清键。
    // 迁移标记防止“用户清空列表”后下次启动又被旧键复活。
    // 读取被冻结时不能迁移，否则迁移保存会覆盖读不了的原文件。
    if (!resetToEmpty && !m_storageBlocked && !AppSettings::playlistsMigrated()) {
        bool canMarkMigrated = true;
        bool imported = false;
        if (music.isEmpty()) {
            const QVector<MediaItem> legacyMusic =
                playlistFromJson(AppSettings::playlist(MediaType::Music));
            if (!legacyMusic.isEmpty()) {
                music = legacyMusic;
                imported = true;
            }
        }
        if (video.isEmpty()) {
            const QVector<MediaItem> legacyVideo =
                playlistFromJson(AppSettings::playlist(MediaType::Video));
            if (!legacyVideo.isEmpty()) {
                video = legacyVideo;
                imported = true;
            }
        }
        if (imported) {
            canMarkMigrated = PlaylistStore::saveAll(music, video);
            if (canMarkMigrated) {
                MVP_LOG_INFO(lcPlaylist) << "已把旧 QSettings 播放列表迁移到 Data/playlists.json";
            } else {
                // 迁移内容已经显示在界面里，但没写进主文件；必须标脏，
                // 否则用户直接退出时 m_dirty 仍为 false，列表会在下次启动消失。
                setDirty(true);
                MVP_LOG_WARNING(lcPlaylist) << "播放列表迁移失败，保留旧 QSettings 数据待下次重试";
            }
        }
        if (canMarkMigrated) {
            AppSettings::setPlaylistsMigrated(true);
            AppSettings::clearLegacyPlaylists();
        }
    }

    // 提示数量必须和模型实际显示的一致；旧列表里的重复条目先按同一规则去掉。
    const int loadedCount = music.size() + video.size();
    music = dedupeMediaItems(music);
    video = dedupeMediaItems(video);
    const bool dedupeChanged = music.size() + video.size() != loadedCount;
    m_musicModel->setItems(music);
    m_videoModel->setItems(video);
    if (dedupeChanged && !m_storageBlocked) {
        // 去重后的列表要立即回写；否则磁盘里仍留着重复项，下次启动又会“变多”。
        if (PlaylistStore::saveAll(persistentItems(music), persistentItems(video)))
            setDirty(false);
        else
            setDirty(true);
    }

    if (!m_storageBlocked && (!music.isEmpty() || !video.isEmpty())) {
        emit statusMessage(tr("已恢复上次的播放列表：音乐 %1 首，视频 %2 个")
                               .arg(music.size())
                               .arg(video.size()));
    }
}

/// @brief 手动刷新当前播放列表：重新读取磁盘数据并替换模型。
/// @note 刷新必须尊重未保存修改和临时试听条目：前者尚未写入 playlists.json，
///       后者按设计不会持久化，直接重建模型会让它们无声消失，所以先确认。
///       正在播放的条目按身份重新定位行号，避免模型重建后上一首/下一首
///       指向别的条目；刷新后条目已不存在时才停止播放。
bool PlaylistController::refreshPlaylist(MediaType type)
{
    PlaylistModel *model = modelFor(type);
    if (model == nullptr)
        return false;

    const PlaylistStore::LoadResult loadResult = PlaylistStore::loadAll();
    m_storageBlocked = loadResult.storageBlocked;
    if (m_storageBlocked) {
        MVP_LOG_ERROR(lcPlaylist) << "手动刷新播放列表失败，读取被冻结：" << loadResult.message;
        emit errorStatusMessage(loadResult.message);
        return false;
    }

    const QString listName = type == MediaType::Video ? tr("视频列表") : tr("音乐列表");
    int previewCount = 0;
    for (int row = 0; row < model->rowCount(); ++row) {
        if (model->itemAt(row).previewOnly)
            ++previewCount;
    }

    QStringList discarded;
    if (m_dirty)
        discarded.append(tr("当前列表可能有未保存修改"));
    if (previewCount > 0)
        discarded.append(tr("%1 个临时试听条目").arg(previewCount));
    if (!discarded.isEmpty() && m_confirmDestructive) {
        QWidget *dialogParent = m_ui.tabs != nullptr ? m_ui.tabs->window() : nullptr;
        const QMessageBox::StandardButton answer = QMessageBox::question(
            dialogParent, tr("刷新%1").arg(listName),
            tr("刷新会用 Data/playlists.json 的磁盘内容重建%1。\n%2。\n\n确定继续？")
                .arg(listName, discarded.join(tr("；"))),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
            return false;
    }

    QVector<MediaItem> refreshed = type == MediaType::Video ? loadResult.video
                                                           : loadResult.music;
    refreshed = dedupeMediaItems(refreshed);

    // 菜单刷新时当前行通常是右键选中的条目；按身份恢复第一项选中，
    // 避免用户点完刷新后列表变成“没有任何选中”的状态。
    QString selectedIdentity;
    for (int row : selectedSourceRows(type)) {
        if (row >= 0 && row < model->rowCount()) {
            selectedIdentity = mediaIdentity(model->itemAt(row));
            break;
        }
    }

    const bool playingThisList =
        m_player != nullptr && m_player->playlist() == model && m_player->hasCurrentItem();
    const int oldPlayingRow = playingThisList ? m_player->currentRow() : -1;
    const QString playingIdentity =
        playingThisList ? mediaIdentity(m_player->currentItem()) : QString();

    model->setItems(refreshed);

    if (!playingIdentity.isEmpty()) {
        int newRow = -1;
        for (int row = 0; row < model->rowCount(); ++row) {
            if (mediaIdentity(model->itemAt(row)) == playingIdentity) {
                newRow = row;
                break;
            }
        }
        if (newRow >= 0) {
            // 正在播放的内容没有变化，只把保存的行号同步到刷新后的位置。
            m_player->onPlaylistRowsReordered(newRow);
        } else {
            // 条目已从刷新后的列表中消失，不能继续让旧行号指向新列表的其他内容。
            m_player->onPlaylistRowRemoved(oldPlayingRow);
            emit playbackInvalidated();
        }
    }

    if (!selectedIdentity.isEmpty()) {
        for (int row = 0; row < model->rowCount(); ++row) {
            if (mediaIdentity(model->itemAt(row)) == selectedIdentity) {
                selectSourceRow(type, row);
                break;
            }
        }
    }

    // 只刷新当前列表，但 m_dirty 是两个列表共用的全局标记：另一个列表若还有
    // 未保存修改，不能在这里被误清成“已保存”；从快照恢复时仍要继续标脏。
    setDirty(m_dirty || loadResult.recoveredFromBackup);
    if (!loadResult.message.isEmpty())
        emit statusMessage(loadResult.message);
    const QString countText = type == MediaType::Music ? tr("%1 首").arg(refreshed.size())
                                                       : tr("%1 个").arg(refreshed.size());
    emit statusMessage(tr("已刷新%1：%2").arg(listName, countText));
    MVP_LOG_INFO(lcPlaylist) << "手动刷新播放列表" << listName << refreshed.size();
    return true;
}

/// @brief 退出前保存“当时正在播放的条目”。
/// @note 用 mediaIdentity() 而不是行号：下次启动前列表可能被搜索/下载改写，
///       行号会漂移，身份仍能唯一定位同一条目。
void PlaylistController::rememberPlayingItem()
{
    if (m_player == nullptr || !m_player->hasCurrentItem())
        return;

    PlaylistModel *playingModel = m_player->playlist();
    MediaType type = MediaType::Music;
    if (playingModel == m_videoModel) {
        type = MediaType::Video;
    } else if (playingModel != m_musicModel) {
        // 搜索窗口的临时列表不属于播放列表，退出后不存在，记录也没有意义。
        return;
    }

    const MediaItem current = m_player->currentItem();
    // 试听条目只在当前会话存在，播放列表保存时会被过滤掉；不能拿它当恢复目标。
    if (current.previewOnly)
        return;
    const int row = playingModel->indexOf(current);
    if (row < 0)
        return;

    AppSettings::setLastPlayedItem(type == MediaType::Video ? 1 : 0,
                                  mediaIdentity(playingModel->itemAt(row)));
}

/// @brief 启动后恢复上次退出时正在播放的条目为默认选中项。
/// @note 只选中、不自动播放：沿用用户原有的启动行为，按播放键才起播。
void PlaylistController::restoreLastSelection()
{
    const int typeValue = AppSettings::lastPlayedItemType();
    const QString identity = AppSettings::lastPlayedItemIdentity();
    if (typeValue < 0 || identity.isEmpty())
        return;

    const MediaType type = typeValue == 1 ? MediaType::Video : MediaType::Music;
    PlaylistModel *model = modelFor(type);
    int row = -1;
    for (int i = 0; i < model->size(); ++i) {
        if (mediaIdentity(model->itemAt(i)) == identity) {
            row = i;
            break;
        }
    }
    if (row < 0)
        return;

    // 先切到条目所属页签，再选中；视频条目会展开剧集分组。
    m_ui.tabs->setCurrentIndex(type == MediaType::Video ? 1 : 0);
    selectSourceRow(type, row);
}

/// @brief 300ms 防抖保存，用 generation 丢弃过期回调；读取冻结时直接跳过。
void PlaylistController::scheduleSave()
{
    if (m_storageBlocked)
        return;
    const int generation = ++m_saveGeneration;
    QTimer::singleShot(300, this, [this, generation] {
        if (generation != m_saveGeneration)
            return;
        if (!save())
            MVP_LOG_WARNING(lcPlaylist) << "视频进度写入播放列表失败，等待下次保存重试";
    });
}

/// @brief 立即把两个列表写入 Data/playlists.json。
/// @return 成功返回 true；读取被冻结或写盘失败返回 false，并保留 dirty 标记供重试。
bool PlaylistController::save()
{
    // 任何同步保存都让排队中的防抖保存失效。
    ++m_saveGeneration;
    if (m_storageBlocked) {
        MVP_LOG_WARNING(lcPlaylist) << "播放列表未能安全读取，拒绝保存";
        emit errorStatusMessage(
            tr("播放列表未能安全读取，已禁止保存以避免覆盖原文件；请检查 Data/playlists.json 后重启"));
        return false;
    }

    if (PlaylistStore::saveAll(persistentItems(m_musicModel->items()),
                               persistentItems(m_videoModel->items()))) {
        setDirty(false);
        return true;
    }

    MVP_LOG_WARNING(lcPlaylist) << "播放列表保存失败";
    // 不丢用户刚做的修改：界面保留，页签标 *，右键菜单提供重试。
    setDirty(true);
    emit errorStatusMessage(
        tr("播放列表保存失败：无法写入数据目录（可能是磁盘空间不足或目录不可写）；"
           "修改仍保留，可在列表右键“重试保存”"));
    return false;
}

/// @brief 用户主动保存（右键“保存列表”）：无修改时直接提示，不重复写盘。
/// @return 列表已是最新或写入成功返回 true。
bool PlaylistController::saveNow()
{
    if (m_storageBlocked)
        return save();
    if (!m_dirty) {
        emit statusMessage(tr("播放列表已是最新，没有需要保存的修改"));
        return true;
    }
    if (save()) {
        emit statusMessage(tr("播放列表已保存"));
        return true;
    }
    return false;
}

/// @brief 保存失败后的重试入口；读取被冻结时仍拒绝写盘。
/// @return 无修改或重试成功返回 true。
bool PlaylistController::retrySave()
{
    if (!m_dirty)
        return true;
    if (m_storageBlocked) {
        emit errorStatusMessage(
            tr("播放列表未能安全读取，仍禁止保存；请检查 Data/playlists.json 后重启"));
        return false;
    }
    if (!PlaylistStore::saveAll(persistentItems(m_musicModel->items()),
                                persistentItems(m_videoModel->items()))) {
        MVP_LOG_WARNING(lcPlaylist) << "播放列表重试保存仍失败";
        emit errorStatusMessage(
            tr("播放列表仍未保存：数据目录写入失败，修改继续保留"));
        return false;
    }
    setDirty(false);
    emit statusMessage(tr("播放列表已重新保存"));
    return true;
}

/// @brief 更新未保存标记并刷新页签标题上的 "*"。
void PlaylistController::setDirty(bool dirty)
{
    if (m_dirty == dirty)
        return;
    m_dirty = dirty;
    refreshTabTitles();
}

void PlaylistController::refreshTabTitles()
{
    const QString suffix = m_dirty ? tr(" *") : QString();
    m_ui.tabs->setTabText(0, m_musicTabTitle + suffix);
    m_ui.tabs->setTabText(1, m_videoTabTitle + suffix);
    const QString tip = m_dirty ? tr("有修改尚未保存，右键列表可重试保存") : QString();
    m_ui.tabs->setTabToolTip(0, tip);
    m_ui.tabs->setTabToolTip(1, tip);
}

void PlaylistController::ensurePlaylist()
{
    if (m_player->playlist() == nullptr) {
        m_player->setPlaylist(activeModel());
        return;
    }
    if (!m_player->hasCurrentItem() && m_player->playlist() != activeModel())
        m_player->setPlaylist(activeModel());
}

void PlaylistController::playItem(const MediaItem &item)
{
    if (!item.isValid())
        return;

    // 试听只是音乐搜索的临时语义：用户点视频结果是要正常观看，
    // 不应把它临时化、也不应在列表里显示“试听/不持久化”。
    if (item.type == MediaType::Video) {
        addSearchItem(item, MediaType::Video);
        const int row = m_videoModel->indexOf(item);
        if (row < 0)
            return;
        m_player->setPlaylist(m_videoModel);
        m_player->playRow(row);
        m_ui.tabs->setCurrentIndex(1);
        return;
    }

    PlaylistModel *model = modelFor(item.type);
    // 搜索结果试听只临时进模型；不能顺手 save()，否则用户只是点开听一下，
    // 列表文件就被悄悄改写。previewOnly 由所有保存入口统一过滤。
    MediaItem preview = item;
    preview.previewOnly = true;
    const int existing = model->indexOf(preview);
    if (existing >= 0) {
        const bool permanent = !model->itemAt(existing).previewOnly;
        // 同一条目重搜后可能拿到新的签名直链。试听必须刷新模型里的可变字段，
        // 否则 indexOf() 会定位到旧行并继续播放已经过期的地址。
        if (model->refreshItem(existing, preview) && permanent)
            save(); // 只刷新已持久化条目时写回列表；试听条目仍不落盘
    } else {
        model->addItem(preview);
    }
    const int row = model->indexOf(item);
    if (row < 0)
        return;

    m_player->setPlaylist(model);
    m_player->playRow(row);
    m_ui.tabs->setCurrentIndex(item.type == MediaType::Video ? 1 : 0);
}

void PlaylistController::addSearchItem(const MediaItem &item, MediaType type)
{
    addSearchItems({item}, type);
}

/// @brief 批量加入搜索结果：同一部剧的几十集只触发一次保存。
/// @note 单条仍沿用原来的“已存在则刷新地址/提升试听”语义；批量模式额外
///       汇总新增、刷新、重复数量，避免 129 集逐条写盘并覆盖状态栏 129 次。
void PlaylistController::addSearchItems(const QVector<MediaItem> &items, MediaType type)
{
    if (items.isEmpty())
        return;

    PlaylistModel *model = modelFor(type);
    int added = 0;
    int refreshed = 0;
    int skipped = 0;
    // 分组大小按本次整组加入的条目统计；右键“加入视频列表（共 N 集）”会把
    // 全部剧集一次传进来，播放列表据此在树里折叠成一行。
    QHash<QString, int> collectionCounts;
    for (const MediaItem &item : items) {
        if (type != MediaType::Video || item.collectionKey.isEmpty())
            continue;
        MediaItem copy = item;
        copy.type = type;
        copy.collectionTitle = collectionTitleFor(copy);
        const QString groupKey = PlaylistTreeModel::groupKeyForItem(copy);
        if (!groupKey.isEmpty())
            ++collectionCounts[groupKey];
    }
    for (const MediaItem &original : items) {
        MediaItem copy = original;
        copy.type = type;
        copy.previewOnly = false;
        QString groupKey;
        if (type == MediaType::Video && !copy.collectionKey.isEmpty()) {
            copy.collectionTitle = collectionTitleFor(copy);
            groupKey = PlaylistTreeModel::groupKeyForItem(copy);
            copy.collectionSize = collectionCounts.value(groupKey, 1);
        }

        if (model->addItem(copy)) {
            ++added;
            continue;
        }
        const int existing = model->indexOf(copy);
        if (existing >= 0 && model->refreshItem(existing, copy)) {
            ++refreshed;
            continue;
        }
        ++skipped;
    }

    if (added == 0 && refreshed == 0) {
        emit statusMessage(type == MediaType::Music ? tr("音乐列表中已存在")
                                                    : tr("视频列表中已存在"));
        return;
    }

    if (!save())
        return;

    if (items.size() == 1 && added == 1) {
        emit statusMessage(type == MediaType::Music ? tr("已加入音乐列表")
                                                    : tr("已加入视频列表"));
        return;
    }
    QString text = type == MediaType::Music
                       ? tr("已加入音乐列表：新增 %1 首").arg(added)
                       : tr("已加入视频列表：新增 %1 集").arg(added);
    if (refreshed > 0)
        text += type == MediaType::Music ? tr("，更新 %1 首").arg(refreshed)
                                         : tr("，更新 %1 集").arg(refreshed);
    if (skipped > 0)
        text += type == MediaType::Music ? tr("，跳过重复 %1 首").arg(skipped)
                                         : tr("，跳过重复 %1 集").arg(skipped);
    emit statusMessage(text);
}

/// @brief 临时试听整张歌单：只把未保存的曲目以临时条目放进音乐列表。
/// @note previewOnly 条目不会写盘；已保存的同 identity 曲目仍保持永久，
///       这样用户试听后想保留时，右键“保存到播放列表”只作用于真正新增的曲目。
int PlaylistController::previewPlaylist(const QVector<MediaItem> &items, bool startPlayback)
{
    PlaylistModel *model = m_musicModel;
    if (model == nullptr || items.isEmpty()) {
        emit statusMessage(tr("歌单没有可临时播放的曲目"));
        return -1;
    }

    // 上一轮试听条目只是临时上下文；开始新一轮试听先清掉，避免多张歌单
    // 的 [临时] 行在音乐列表里不断堆积。已提升为永久的条目不在清理范围内。
    discardPreviewRows(MediaType::Music);

    QVector<int> rows;
    rows.reserve(items.size());
    int added = 0;
    int refreshed = 0;
    for (const MediaItem &original : items) {
        MediaItem copy = original;
        copy.type = MediaType::Music;
        copy.previewOnly = true;
        if (!copy.isValid())
            continue;

        int row = model->indexOf(copy);
        if (row < 0) {
            if (!model->addItem(copy))
                continue;
            row = model->indexOf(copy);
            ++added;
        } else {
            // 同 identity 的永久条目只刷新可变字段；refreshItem 会保留
            // previewOnly=false，不会因为一次试听把已保存的歌曲降级。
            model->refreshItem(row, copy);
            ++refreshed;
        }
        if (row >= 0 && !rows.contains(row))
            rows.append(row);
    }

    if (rows.isEmpty()) {
        emit statusMessage(tr("歌单没有可临时播放的曲目"));
        return -1;
    }

    const int firstRow = rows.first();
    if (startPlayback) {
        if (m_ui.tabs != nullptr)
            m_ui.tabs->setCurrentIndex(0);
        m_player->setPlaylist(model);
        m_player->playRow(firstRow);
    }

    QString text = tr("已临时载入歌单：%1 首").arg(rows.size());
    if (added > 0)
        text += tr("，新增临时条目 %1 首").arg(added);
    if (refreshed > 0)
        text += tr("，%1 首已在列表").arg(refreshed);
    text += tr("；临时条目不写入播放列表");
    emit statusMessage(text);
    return firstRow;
}

/// @brief 丢弃全部临时条目，供新一轮歌单试听前清场。
/// @note 不触发保存：previewOnly 条目本来就会被 persistentItems() 过滤；
///       同步释放缓存句柄并清理缓存，避免试听歌单切换后留下孤儿文件。
void PlaylistController::discardPreviewRows(MediaType type)
{
    PlaylistModel *model = modelFor(type);
    if (model == nullptr)
        return;

    QVector<int> rows;
    for (int row = 0; row < model->rowCount(); ++row) {
        if (model->itemAt(row).previewOnly)
            rows.append(row);
    }
    if (rows.isEmpty())
        return;

    const bool playing = (m_player->playlist() == model);
    bool removedCurrent = false;
    const int currentRow = playing ? m_player->currentRow() : -1;

    // 从后往前删，避免前面的行号因后面的删除而移动。
    for (int i = rows.size() - 1; i >= 0; --i) {
        const int row = rows.at(i);
        if (row < 0 || row >= model->rowCount())
            continue;
        const MediaItem item = model->itemAt(row);
        if (!item.previewOnly)
            continue;
        if (playing && row == currentRow)
            removedCurrent = true;

        if (!model->removeRow(row))
            continue;
        if (playing)
            m_player->onPlaylistRowRemoved(row);
        // 播放器停止后代理线程可能仍保留缓存句柄，先释放再删除。
        m_player->releaseStreamCacheForItem(item);
        removeCacheAfterPlayback(item);
    }

    if (removedCurrent)
        emit playbackInvalidated();
}

/// @brief 逐个导入本地文件；专用/加密格式统一拦截并汇总提示。
/// @param type 目标列表类型，决定条目归入音乐或影视。
/// @param files 待导入的本地路径列表。
/// @param collectionKey 非空时把这一批文件标记为同一部剧；本地文件夹导入用。
/// @param collectionTitle 剧名；为空时由调用方保证 key 仍能独立分组。
/// @note 标题去掉扩展名；同目录同名 .lrc 自动作为本地歌词；同名条目由模型去重。
///       被拦下的格式按客户端分组提示，并阻止整批静默失败。
void PlaylistController::addLocalFiles(MediaType type, const QStringList &files,
                                       const QString &collectionKey,
                                       const QString &collectionTitle)
{
    PlaylistModel *model = modelFor(type);
    int added = 0;
    int updated = 0;
    QStringList skippedFiles;
    QStringList skippedSuffixes;

    // 先算整部剧的最终集数，并把 collectionSize 直接写进每一条待插入/
    // 待刷新的条目。不能等全部插完再逐行回写：树模型会把每次 dataChanged
    // 都当成结构变化重建，几百集的文件夹会因此反复重建、卡住界面。
    int collectionSize = 0;
    if (type == MediaType::Video && !collectionKey.isEmpty()) {
        QSet<QString> candidatePaths;
        for (const QString &path : files) {
            const QFileInfo info(path);
            if (proprietaryPlayerForSuffix(info.suffix()).isEmpty())
                candidatePaths.insert(info.absoluteFilePath());
        }
        // 已在列表里、但本次文件夹里没有的旧集仍属于这部剧，不能漏算；
        // 文件夹内已有的集由 candidatePaths 统一计数，避免重复。
        for (int row = 0; row < model->size(); ++row) {
            const MediaItem current = model->itemAt(row);
            if (current.collectionKey == collectionKey
                && !candidatePaths.contains(current.url.toLocalFile())) {
                ++collectionSize;
            }
        }
        collectionSize += candidatePaths.size();
    }

    for (const QString &path : files) {
        const QFileInfo info(path);
        const QString suffix = info.suffix().toLower();
        const QString proprietaryPlayer = proprietaryPlayerForSuffix(suffix);
        if (!proprietaryPlayer.isEmpty()) {
            skippedFiles.append(info.fileName());
            if (!skippedSuffixes.contains(suffix))
                skippedSuffixes.append(suffix);
            continue;
        }

        MediaItem item;
        item.type = type;
        // 列表标题不显示扩展名，避免 “xxx.mp3” 与在线条目的观感不一致
        item.title = info.completeBaseName().isEmpty() ? info.fileName() : info.completeBaseName();
        item.url = QUrl::fromLocalFile(info.absoluteFilePath());
        item.online = false;
        if (type == MediaType::Video && !collectionKey.isEmpty()) {
            item.collectionKey = collectionKey;
            item.collectionTitle = collectionTitle;
            item.collectionSize = collectionSize;
        }

        // 同名 .lrc 作为本地歌词
        const QString lyricPath = info.absolutePath() + QLatin1Char('/')
                                + info.completeBaseName() + QStringLiteral(".lrc");
        if (QFileInfo::exists(lyricPath))
            item.lyricUrl = QUrl::fromLocalFile(lyricPath);

        // 之前单独加过的同一文件再次通过文件夹导入时，不新增重复行；
        // 但如果这次带了剧集分组信息，必须刷新已有行，否则用户会看到
        // “新文件加不进来、旧文件也不折叠”的半成品状态。
        const int existingRow = model->indexOf(item);
        if (existingRow >= 0) {
            if (!collectionKey.isEmpty() && model->refreshItem(existingRow, item))
                ++updated;
            continue;
        }

        // 下载完成的条目保留了 webUrl，身份是“网页 + 标题”，与纯本地文件
        // 的“路径”身份不同；但同一个磁盘文件不能因此再加一遍。这里按
        // URL 兜底命中已有本地行，只补剧集分组，不覆盖在线剧名。
        int samePathRow = -1;
        for (int row = 0; row < model->size(); ++row) {
            const MediaItem current = model->itemAt(row);
            if (!current.online && current.url == item.url) {
                samePathRow = row;
                break;
            }
        }
        if (samePathRow >= 0) {
            if (!collectionKey.isEmpty()) {
                MediaItem current = model->itemAt(samePathRow);
                bool metadataChanged = false;
                if (current.collectionKey != item.collectionKey) {
                    current.collectionKey = item.collectionKey;
                    metadataChanged = true;
                }
                if (current.collectionTitle != item.collectionTitle) {
                    current.collectionTitle = item.collectionTitle;
                    metadataChanged = true;
                }
                if (current.collectionSize != item.collectionSize) {
                    current.collectionSize = item.collectionSize;
                    metadataChanged = true;
                }
                if (!item.lyricUrl.isEmpty() && current.lyricUrl != item.lyricUrl) {
                    current.lyricUrl = item.lyricUrl;
                    metadataChanged = true;
                }
                if (metadataChanged && model->updateItem(samePathRow, current))
                    ++updated;
            }
            continue;
        }

        if (model->addItem(item))
            ++added;
    }

    if (!skippedFiles.isEmpty()) {
        QStringList players;
        for (const QString &suffix : skippedSuffixes) {
            const QString player = proprietaryPlayerForSuffix(suffix);
            if (!player.isEmpty() && !players.contains(player))
                players.append(player);
        }

        QWidget *parentWidget = qobject_cast<QWidget *>(parent());
        QMessageBox box(parentWidget);
        box.setIcon(QMessageBox::Information);
        box.setWindowTitle(tr("播放器专用格式"));
        box.setText(tr("已跳过 %1 个专用格式文件").arg(skippedFiles.size()));
        box.setInformativeText(
            tr("这些文件是其他播放器的专用/加密缓存格式，当前播放器不保证能直接播放正片。\n"
               "请用对应客户端打开，或在客户端内转码/导出为 MP4、MKV 后再加入列表。\n"
               "涉及客户端：%1\n"
               "若文件只是改了后缀，可先改回 .mp4/.mkv 再试。")
                .arg(players.join(QStringLiteral("、"))));
        box.setDetailedText(skippedFiles.join(QLatin1Char('\n')));
        box.exec();
    }

    const bool changed = added > 0 || updated > 0;
    if (changed) {
        if (save()) {
            QString message;
            if (added > 0) {
                message = tr("已添加 %1 个文件").arg(added);
                if (updated > 0)
                    message += tr("，并更新 %1 个已有条目的剧集归属").arg(updated);
            } else {
                message = tr("已更新 %1 个已有条目的剧集归属").arg(updated);
            }
            if (!skippedFiles.isEmpty())
                message += tr("，跳过 %1 个专用格式文件").arg(skippedFiles.size());
            emit statusMessage(message);
        }
    } else if (!skippedFiles.isEmpty()) {
        emit statusMessage(tr("已跳过 %1 个专用格式文件").arg(skippedFiles.size()));
    } else {
        emit statusMessage(tr("列表中已存在相同文件"));
    }
    MVP_LOG_INFO(lcPlaylist) << "加载本地文件" << (type == MediaType::Music ? "音乐" : "视频") << "共"
                       << files.size() << "个，新增" << added << "个，更新" << updated
                       << "个，跳过专用格式" << skippedFiles.size() << "个";
}

bool PlaylistController::updateDownloadedItem(const MediaItem &source, const QString &localPath)
{
    if (localPath.isEmpty())
        return false;
    const QFileInfo info(localPath);
    // 只判断 exists 会把 0 字节的半成品/占位文件当成下载成功，随后播放必失败。
    if (!info.exists() || info.size() <= 0) {
        MVP_LOG_WARNING(lcPlaylist) << "下载结果不是可用文件" << localPath
                              << (info.exists() ? info.size() : -1);
        return false;
    }

    const QString identity = mediaIdentity(source);
    const QUrl localUrl = QUrl::fromLocalFile(info.absoluteFilePath());
    bool changed = false;

    // 下载时的条目类型可能和实际加入的列表不同（例如把视频加入音乐列表）。
    // 两张列表都按来源身份查找，命中哪张就更新哪张。
    for (PlaylistModel *model : {m_musicModel, m_videoModel}) {
        for (int row = 0; row < model->size(); ++row) {
            MediaItem item = model->itemAt(row);
            if (mediaIdentity(item) != identity)
                continue;

            item.url = localUrl;
            item.online = false;
            item.sourceId.clear();
            // webUrl 是稳定身份：保留它，才能让同一首歌的在线搜索结果继续
            // 命中这条本地记录，而不是再次被当成新条目加入。
            item.sourceOrigin = QUrl();
            item.headers.clear();
            item.alternateUrls.clear();
            item.positionMs = 0;
            // 下载完成说明用户明确要保留这条内容，试听标记不再生效。
            item.previewOnly = false;
            item.streamScope.clear();
            if (model->updateItem(row, item)) {
                changed = true;
                MVP_LOG_INFO(lcPlaylist) << "下载完成后列表条目已改为本地来源" << item.title
                                   << localUrl.toLocalFile();
            }
        }
    }

    if (changed) {
        if (save())
            emit statusMessage(tr("下载完成，播放列表中的同源条目已更新为本地文件"));
    }
    return changed;
}

bool PlaylistController::promotePreviewRow(MediaType type, int row)
{
    PlaylistModel *model = modelFor(type);
    if (row < 0 || row >= model->rowCount())
        return false;
    MediaItem item = model->itemAt(row);
    if (!item.previewOnly)
        return true;

    // 试听条目原本被保存入口统一过滤；用户明确选择“保存到播放列表”后
    // 先清掉标记再保存，否则仍然会被 persistentItems 排除。
    item.previewOnly = false;
    if (!model->updateItem(row, item)) {
        emit statusMessage(tr("无法保存该条目：列表里已存在相同内容"));
        return false;
    }
    if (!save())
        return false;

    emit statusMessage(tr("已保存到播放列表：%1").arg(item.displayName()));
    return true;
}

/// @brief 弹出本地文件选择框并导入。
/// @param type 目标列表类型。
void PlaylistController::chooseLocalFiles(MediaType type)
{
    QWidget *parent = m_ui.tabs != nullptr ? m_ui.tabs->window() : nullptr;
    const QString filter = localFileDialogFilter(type);
    const QStringList files = QFileDialog::getOpenFileNames(
        parent, type == MediaType::Music ? tr("选择音乐文件") : tr("选择视频文件"),
        AppSettings::lastDir(), filter);
    if (files.isEmpty())
        return;

    AppSettings::setLastDir(QFileInfo(files.first()).absolutePath());
    addLocalFiles(type, files);
}

/// @brief 扫描本地文件夹中的可导入视频。
/// @note 递归子目录，便于“第一季/第二季”这类分层目录一次性导入；
///       结果是相对路径的自然排序，`第 2 集` 不会排到 `第 10 集` 后面。
QStringList PlaylistController::localFolderFiles(MediaType type, const QString &folder) const
{
    QStringList files;
    if (folder.isEmpty() || !QFileInfo(folder).isDir())
        return files;

    const QStringList &allowed = type == MediaType::Music ? localMusicSuffixes()
                                                          : localVideoSuffixes();
    QDirIterator iterator(folder, QDir::Files | QDir::Readable,
                          QDirIterator::Subdirectories);
    while (iterator.hasNext()) {
        const QString path = iterator.next();
        const QString suffix = QFileInfo(path).suffix().toLower();
        const bool supported = allowed.contains(suffix);
        // 专用格式先收进来，交给 addLocalFiles 走统一提示，不能静默忽略。
        const bool proprietary =
            type == MediaType::Video && !proprietaryPlayerForSuffix(suffix).isEmpty();
        if (supported || proprietary)
            files.append(path);
    }

    QDir root(folder);
    QCollator collator;
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(files.begin(), files.end(), [&collator, &root](const QString &left,
                                                             const QString &right) {
        const int compared =
            collator.compare(root.relativeFilePath(left), root.relativeFilePath(right));
        return compared < 0;
    });
    return files;
}

/// @brief 导入一个本地影视文件夹，并把它折叠成一部剧。
/// @param type 目标列表类型；界面只对视频列表开放。
/// @param folder 用户选择的文件夹。
/// @note collectionKey 使用规范绝对路径：同一个文件夹再次导入会命中同一组，
///       不同文件夹即使同名也不会被误并成一部剧。
void PlaylistController::addLocalFolder(MediaType type, const QString &folder)
{
    const QFileInfo folderInfo(folder);
    if (!folderInfo.exists() || !folderInfo.isDir()) {
        emit errorStatusMessage(tr("所选文件夹不存在或无法访问"));
        return;
    }

    const QString canonical = folderInfo.canonicalFilePath();
    const QString root = canonical.isEmpty() ? folderInfo.absoluteFilePath()
                                             : canonical;
    const QStringList files = localFolderFiles(type, root);
    if (files.isEmpty()) {
        emit statusMessage(type == MediaType::Music
                               ? tr("所选文件夹中没有可添加的音乐文件")
                               : tr("所选文件夹中没有可添加的影视文件"));
        return;
    }

    QString collectionTitle = QFileInfo(root).fileName();
    if (collectionTitle.isEmpty())
        collectionTitle = QDir(root).dirName();
    if (collectionTitle.isEmpty())
        collectionTitle = type == MediaType::Music ? tr("本地音乐") : tr("本地影视");
    const QString collectionKey = QStringLiteral("local:") + QDir::cleanPath(root);

    AppSettings::setLastDir(root);
    addLocalFiles(type, files, collectionKey, collectionTitle);
}

/// @brief 弹出文件夹选择框并导入整部本地剧集。
/// @param type 目标列表类型。
void PlaylistController::chooseLocalFolder(MediaType type)
{
    QWidget *parent = m_ui.tabs != nullptr ? m_ui.tabs->window() : nullptr;
    const QString folder = QFileDialog::getExistingDirectory(
        parent, type == MediaType::Music ? tr("选择音乐文件夹")
                                         : tr("选择影视文件夹"),
        AppSettings::lastDir(), QFileDialog::ShowDirsOnly);
    if (folder.isEmpty())
        return;

    addLocalFolder(type, folder);
}

/// @brief 生成打开文件对话框的过滤器字符串。
/// @param type 目标列表类型。
/// @return 音乐只列常见音频后缀；影视先列常见视频后缀，再单列一组
///         “播放器专用格式”，让用户能看到文件，但导入时仍会被拦截提示。
QString PlaylistController::localFileDialogFilter(MediaType type)
{
    if (type == MediaType::Music) {
        return tr("音乐文件 (%1);;所有文件 (*)")
            .arg(suffixFilterPatterns(localMusicSuffixes()));
    }

    // 专用格式单独列一组，用户能看见文件，但导入时会统一拦截并提示。
    const QString proprietaryFilter =
        tr("播放器专用格式 (%1);;").arg(proprietaryVideoFilterPatterns());
    return tr("视频文件 (%1);;%2所有文件 (*)")
        .arg(suffixFilterPatterns(localVideoSuffixes()), proprietaryFilter);
}

void PlaylistController::bindView(QAbstractItemView *view, PlaylistModel *model, MediaType type)
{
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(view, &QWidget::customContextMenuRequested, this,
            [this, view, model, type](const QPoint &pos) {
                showContextMenu(type, view, model, pos);
            });

    // 选中一行后按 Delete 直接移除；Ctrl/Shift 多选时删除全部选中项，
    // 视频分组节点会展开成整组。
    auto *shortcut = new QShortcut(QKeySequence::Delete, view);
    shortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(shortcut, &QShortcut::activated, this, [this, type] {
        removeSelectedRows(type);
    });
}

int PlaylistController::sourceRowForIndex(MediaType type, const QModelIndex &index) const
{
    if (!index.isValid())
        return -1;
    if (type == MediaType::Video)
        return m_videoTreeModel != nullptr ? m_videoTreeModel->sourceRow(index) : -1;
    return index.row();
}

bool PlaylistController::isGroupIndex(MediaType type, const QModelIndex &index) const
{
    return type == MediaType::Video && m_videoTreeModel != nullptr && index.isValid()
           && m_videoTreeModel->isGroup(index);
}

/// @brief 单击剧头展开/收起；双击只切换一次且不再播放第 1 集。
/// @note 分支区已关闭，没有了原生箭头，剧头行的任意位置都由这里统一切换。
bool PlaylistController::eventFilter(QObject *watched, QEvent *event)
{
    QListView *musicView = m_ui.musicView;
    if (watched == musicView->viewport()) {
        QPoint pos;
        if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseMove
            || event->type() == QEvent::MouseButtonRelease) {
            pos = static_cast<QMouseEvent *>(event)->position().toPoint();
        }
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
            m_musicDragRows.clear();
            if (mouse->button() == Qt::LeftButton) {
                m_musicPressPos = pos;
                m_musicPressIndex = musicView->indexAt(pos);
                // 按下之前的选区：视图还没处理这次按下，正好是本轮拖拽的“原始选区”。
                m_musicPressRows = selectedSourceRows(MediaType::Music);
            } else {
                m_musicPressIndex = QModelIndex();
                m_musicPressRows.clear();
            }
            // 不拦截：选中、焦点、双击计数都还要交给 QListView 自己处理。
            return QObject::eventFilter(watched, event);
        }
        case QEvent::MouseMove: {
            const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
            if (m_musicDragging) {
                updateMusicDrag(pos);
                // 拖动期间吞掉移动事件：否则视图会同时做框选/悬停焦点切换。
                return true;
            }
            if ((mouse->buttons() & Qt::LeftButton) == 0 || !m_musicPressIndex.isValid()
                || m_musicModel == nullptr) {
                return QObject::eventFilter(watched, event);
            }
            // 按住左键在行上移动时全部自己接管：QListView 的按住拖动是“扩选”，
            // 不接管的话越过阈值之前那几像素就已经把下一条也扩进选区，
            // 拖一条会变成拖两条。
            if ((pos - m_musicPressPos).manhattanLength() < QApplication::startDragDistance())
                return true;
            beginMusicDrag(pos);
            if (m_musicDragging) {
                updateMusicDrag(pos);
                return true;
            }
            return QObject::eventFilter(watched, event);
        }
        case QEvent::MouseButtonRelease: {
            const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() != Qt::LeftButton)
                return QObject::eventFilter(watched, event);
            const bool wasDragging = m_musicDragging;
            // 拖动结束时先按最后位置重排，再清状态；未拖动就是普通单击。
            finishMusicDrag(pos, true);
            m_musicPressIndex = QModelIndex();
            if (wasDragging)
                return true;
            return QObject::eventFilter(watched, event);
        }
        default:
            return QObject::eventFilter(watched, event);
        }
    }
    // Esc 取消拖拽要走视图的按键事件：鼠标事件在 viewport，键盘在 view 本身。
    if (watched == musicView) {
        if (event->type() == QEvent::KeyPress && m_musicDragging
            && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
            finishMusicDrag(QPoint(), false);
            m_musicPressIndex = QModelIndex();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }
    if (watched != m_ui.videoView->viewport())
        return QObject::eventFilter(watched, event);

    QTreeView *view = m_ui.videoView;
    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove:
    case QEvent::DragLeave:
    case QEvent::Drop:
        return handleVideoDragEvent(view, event);
    case QEvent::MouseButtonPress: {
        const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
        m_skipGroupRelease = false;
        m_pressedGroupKey.clear();
        if (mouse->button() == Qt::LeftButton) {
            const QPoint pos = mouse->position().toPoint();
            const QModelIndex index = view->indexAt(pos);
            if (isGroupIndex(MediaType::Video, index)) {
                m_pressedGroupKey = index.data(PlaylistTreeModel::GroupKeyRole).toString();
                m_pressedGroupPos = pos;
            }
        }
        break;
    }
    case QEvent::MouseButtonDblClick: {
        const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
        if (isGroupIndex(MediaType::Video, view->indexAt(mouse->position().toPoint()))) {
            // 第一次单击的释放事件已经完成切换，双击的第二次释放不再切换。
            m_skipGroupRelease = true;
            m_pressedGroupKey.clear();
        }
        break;
    }
    case QEvent::MouseButtonRelease: {
        const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() != Qt::LeftButton)
            break;
        if (m_skipGroupRelease) {
            m_skipGroupRelease = false;
            m_pressedGroupKey.clear();
            break;
        }

        const QString key = m_pressedGroupKey;
        const QPoint pos = mouse->position().toPoint();
        const QPoint pressPos = m_pressedGroupPos;
        m_pressedGroupKey.clear();
        if (key.isEmpty())
            break;
        // 按住拖动（滚动/选择）不算点击，避免滚动列表时误折叠。
        if ((pos - pressPos).manhattanLength() > 4)
            break;

        const QModelIndex index = view->indexAt(pos);
        if (!isGroupIndex(MediaType::Video, index)
            || index.data(PlaylistTreeModel::GroupKeyRole).toString() != key) {
            break;
        }
        view->setExpanded(index, !view->isExpanded(index));
        break;
    }
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

/// @brief 影视列表内部拖拽：DragEnter/Move 交给视图画插入线，Drop 在这里
/// 统一换算成扁平模型新顺序，避免 Qt 默认拖拽直接改树模型而与播放行号脱节。
/// @note 音乐列表已改用手工拖拽，这里只处理影视折叠树。
bool PlaylistController::handleVideoDragEvent(QTreeView *view, QEvent *event)
{
    const QMimeData *mime = nullptr;
    switch (event->type()) {
    case QEvent::DragEnter:
        mime = static_cast<QDragEnterEvent *>(event)->mimeData();
        break;
    case QEvent::DragMove:
        mime = static_cast<QDragMoveEvent *>(event)->mimeData();
        break;
    case QEvent::Drop:
        mime = static_cast<QDropEvent *>(event)->mimeData();
        break;
    case QEvent::DragLeave:
        break;
    default:
        return false;
    }

    const QString expectedMime = QString::fromLatin1(PlaylistMime::VideoRows);
    const bool ownsMime = mime != nullptr && mime->hasFormat(expectedMime);

    if (event->type() == QEvent::DragEnter) {
        if (!ownsMime) {
            // 播放列表只接受自己的行拖拽，不接受外部 URL/文件拖入模型。
            event->ignore();
            return true;
        }
        QStringList selectedGroups;
        const QVector<int> selected = selectedSourceRows(MediaType::Video, &selectedGroups);
        m_videoDragRows = videoRowsForDrag(selected, &m_videoDragGroupKeys);
        // 让基类按 dropIndicatorPosition 画插入位置。
        return false;
    }

    if (event->type() == QEvent::DragMove) {
        if (!ownsMime) {
            event->ignore();
            return true;
        }
        return false;
    }

    if (event->type() == QEvent::DragLeave) {
        m_videoDragRows.clear();
        m_videoDragGroupKeys.clear();
        return false;
    }

    // Drop
    if (!ownsMime) {
        event->ignore();
        return true;
    }
    const QPoint pos = static_cast<QDropEvent *>(event)->position().toPoint();
    QDropEvent *drop = static_cast<QDropEvent *>(event);
    QVector<int> rows = m_videoDragRows;
    QStringList groups = m_videoDragGroupKeys;
    m_videoDragRows.clear();
    m_videoDragGroupKeys.clear();
    if (rows.isEmpty()) {
        QStringList selectedGroups;
        rows = videoRowsForDrag(selectedSourceRows(MediaType::Video, &selectedGroups),
                                &selectedGroups);
        groups = selectedGroups;
    }

    int targetRow = -1;
    bool after = false;
    const QModelIndex index = view->indexAt(pos);
    if (index.isValid()) {
        // 拖到剧集子行时以所属剧头为一个实体；展开/收起状态不影响目标行。
        const QModelIndex top = index.parent().isValid() ? index.parent() : index;
        targetRow = top.data(PlaylistTreeModel::SourceRowRole).toInt();
        const QRect rect = view->visualRect(top);
        after = rect.isValid() && pos.y() >= rect.center().y();
    }
    reorderVideoSelection(rows, groups, targetRow, after);
    drop->setDropAction(Qt::MoveAction);
    drop->accept();
    return true;
}

/// @brief 视口坐标换算成“插到第几行之前”。
/// @param pos 视口坐标。
/// @return 模型坐标插入点；等于 rowCount() 表示追加到末尾，落在空白处也按末尾处理。
int PlaylistController::musicInsertBeforeAt(const QPoint &pos) const
{
    if (m_musicModel == nullptr)
        return -1;
    const int count = m_musicModel->rowCount();
    const QModelIndex index = m_ui.musicView->indexAt(pos);
    if (!index.isValid())
        return count;
    const QRect rect = m_ui.musicView->visualRect(index);
    if (!rect.isValid())
        return index.row();
    // 以行中心为界：上半区插到该行之前，下半区插到该行之后。
    return pos.y() < rect.center().y() ? index.row() : index.row() + 1;
}

/// @brief 插入位置指示线：一条 3px 的强调色横线，贴着目标行的上边缘。
/// @note 只是视觉提示，必须完全穿透鼠标事件，否则会挡住后续拖动判定。
QWidget *PlaylistController::musicDropLine()
{
    if (m_musicDropLine != nullptr)
        return m_musicDropLine;
    QWidget *viewport = m_ui.musicView->viewport();
    m_musicDropLine = new QWidget(viewport);
    m_musicDropLine->setObjectName(QStringLiteral("musicDropLine"));
    m_musicDropLine->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_musicDropLine->setAutoFillBackground(true);
    // 颜色直接取视图的 Highlight，换主题时指示线跟着主题走。
    QPalette pal = m_musicDropLine->palette();
    pal.setColor(QPalette::Window, viewport->palette().color(QPalette::Highlight));
    m_musicDropLine->setPalette(pal);
    m_musicDropLine->hide();
    return m_musicDropLine;
}

/// @brief 越过拖拽阈值：记下要移动的源行，进入手工拖拽状态。
/// @param pos 视口坐标（当前实现只用于初始化，插入点交给 updateMusicDrag）。
void PlaylistController::beginMusicDrag(const QPoint &pos)
{
    Q_UNUSED(pos)
    if (m_musicModel == nullptr || m_musicModel->rowCount() == 0)
        return;
    const int pressedRow = sourceRowForIndex(MediaType::Music, m_musicPressIndex);
    if (pressedRow < 0)
        return;
    // 多选时整块移动；按住的行不在原选区里（如 Ctrl 单击刚加进来）就只拖它自己。
    // 这里必须用按下时的快照，不能读当前选区：QListView 的按住拖动会顺带扩选。
    m_musicDragRows = m_musicPressRows.contains(pressedRow) ? m_musicPressRows
                                                           : QVector<int>{pressedRow};
    m_musicDragging = true;
    musicDropLine();
}

/// @brief 拖动中：更新指示线位置，并在贴近上下边缘时自动滚动。
/// @param pos 视口坐标。
void PlaylistController::updateMusicDrag(const QPoint &pos)
{
    QListView *view = m_ui.musicView;
    if (m_musicModel == nullptr)
        return;
    QWidget *viewport = view->viewport();
    const int count = m_musicModel->rowCount();
    const int insertBefore = musicInsertBeforeAt(pos);

    int y = 0;
    if (insertBefore >= count && count > 0) {
        const QRect last = view->visualRect(m_musicModel->index(count - 1));
        y = last.isValid() ? last.bottom() + 1 : viewport->height() - 3;
    } else if (m_musicModel->index(insertBefore).isValid()) {
        const QRect rect = view->visualRect(m_musicModel->index(insertBefore));
        y = rect.isValid() ? rect.top() : 0;
    }
    QWidget *line = musicDropLine();
    line->setGeometry(6, qBound(0, y - 1, qMax(0, viewport->height() - 3)),
                      qMax(24, viewport->width() - 12), 3);
    line->show();
    line->raise();

    // 贴边自动滚动：长列表里把条目拖到屏幕外的位置也能落到正确插入点。
    const int margin = 24;
    QScrollBar *bar = view->verticalScrollBar();
    if (bar == nullptr)
        return;
    if (pos.y() < margin)
        bar->setValue(bar->value() - 18);
    else if (pos.y() > viewport->height() - margin)
        bar->setValue(bar->value() + 18);
}

/// @brief 结束手工拖拽：commit 时按最后位置重排。
/// @param pos 松开位置（视口坐标）；取消时传空点。
/// @param commit true 落位重排，false 只清状态（Esc 取消）。
/// @return 顺序确实改变返回 true。
bool PlaylistController::finishMusicDrag(const QPoint &pos, bool commit)
{
    const bool wasDragging = m_musicDragging;
    const QVector<int> rows = m_musicDragRows;
    m_musicDragging = false;
    m_musicDragRows.clear();
    if (m_musicDropLine != nullptr)
        m_musicDropLine->hide();
    if (!wasDragging || !commit || rows.isEmpty() || m_musicModel == nullptr)
        return false;
    const int insertBefore = musicInsertBeforeAt(pos);
    if (insertBefore < 0)
        return false;
    return reorderMusicSelection(rows, insertBefore);
}

/// @brief 当前视图选中的源行集合。
/// @param type 列表类型。
/// @param groupKeys 视频分组键；分组节点展开为整组行，子节点只取自身。
/// @return 去重后按源行升序返回。
QVector<int> PlaylistController::selectedSourceRows(MediaType type,
                                                    QStringList *groupKeys) const
{
    QAbstractItemView *view = type == MediaType::Video
                                  ? static_cast<QAbstractItemView *>(m_ui.videoView)
                                  : static_cast<QAbstractItemView *>(m_ui.musicView);
    QVector<int> rows;
    QSet<int> seen;
    QStringList groups;
    QItemSelectionModel *selection = view != nullptr ? view->selectionModel() : nullptr;
    if (selection == nullptr)
        return rows;

    for (const QModelIndex &index : selection->selectedRows(0)) {
        if (!index.isValid())
            continue;
        if (type == MediaType::Video && m_videoTreeModel != nullptr
            && m_videoTreeModel->isGroup(index)) {
            const QString key = m_videoTreeModel->groupKey(index);
            if (!key.isEmpty() && !groups.contains(key))
                groups.append(key);
            const QVector<int> groupRows = m_videoTreeModel->sourceRowsForGroup(key);
            for (int row : groupRows) {
                if (!seen.contains(row)) {
                    seen.insert(row);
                    rows.append(row);
                }
            }
            continue;
        }
        const int row = sourceRowForIndex(type, index);
        if (row >= 0 && !seen.contains(row)) {
            seen.insert(row);
            rows.append(row);
        }
    }

    std::sort(rows.begin(), rows.end());
    if (groupKeys != nullptr)
        *groupKeys = groups;
    return rows;
}

/// @brief 把选中的影视行扩展为“整部剧”拖动集合。
/// @note 影视列表以剧集分组展示，单集行不单独移动；选中任意一集即移动所属剧。
QVector<int> PlaylistController::videoRowsForDrag(const QVector<int> &selectedRows,
                                                  QStringList *groupKeys) const
{
    QVector<int> rows;
    QSet<int> seen;
    QStringList groups;
    for (int row : selectedRows) {
        const MediaItem item = m_videoModel->itemAt(row);
        if (!item.isValid())
            continue;
        const QString key = PlaylistTreeModel::groupKeyForItem(item);
        const QModelIndex group = key.isEmpty() ? QModelIndex()
                                               : m_videoTreeModel->indexForGroup(key);
        if (!key.isEmpty() && group.isValid()) {
            if (!groups.contains(key))
                groups.append(key);
            for (int groupRow : m_videoTreeModel->sourceRowsForGroup(key)) {
                if (!seen.contains(groupRow)) {
                    seen.insert(groupRow);
                    rows.append(groupRow);
                }
            }
        } else if (!seen.contains(row)) {
            seen.insert(row);
            rows.append(row);
        }
    }
    std::sort(rows.begin(), rows.end());
    if (groupKeys != nullptr)
        *groupKeys = groups;
    return rows;
}

/// @brief 音乐列表拖拽：把选中行整体移动到 insertBefore 之前。
/// @param rows 选中源行，可多选且不要求连续。
/// @param insertBefore 移动前模型坐标；等于 rowCount() 表示追加到末尾。
/// @return 顺序确实改变返回 true；越界、空选择或原顺序不变返回 false。
bool PlaylistController::reorderMusicSelection(const QVector<int> &rows, int insertBefore)
{
    PlaylistModel *model = m_musicModel;
    if (rows.isEmpty() || insertBefore < 0 || insertBefore > model->rowCount())
        return false;

    QVector<int> selected = rows;
    std::sort(selected.begin(), selected.end());
    selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
    QSet<int> selectedSet;
    for (int row : std::as_const(selected)) {
        if (row < 0 || row >= model->rowCount())
            return false;
        selectedSet.insert(row);
    }

    // insertBefore 落在选中块内部时，按“未选中行”坐标折算插入点；
    // 这样拖到自身附近不会把块拆开，也不会产生越界。
    int destination = 0;
    for (int row = 0; row < insertBefore; ++row) {
        if (!selectedSet.contains(row))
            ++destination;
    }

    QVector<int> order;
    order.reserve(model->rowCount());
    for (int row = 0; row < model->rowCount(); ++row) {
        if (!selectedSet.contains(row))
            order.append(row);
    }
    for (int i = 0; i < selected.size(); ++i)
        order.insert(destination + i, selected.at(i));

    const bool playingThis = m_player->playlist() == model && m_player->hasCurrentItem();
    const MediaItem playing = playingThis ? m_player->currentItem() : MediaItem();
    QVector<MediaItem> selectedItems;
    for (int row : std::as_const(selected))
        selectedItems.append(model->itemAt(row));

    if (!model->reorderRows(order))
        return false;

    if (playingThis) {
        const int newRow = model->indexOf(playing);
        if (newRow >= 0)
            m_player->onPlaylistRowsReordered(newRow);
    }
    restoreSelection(MediaType::Music, selectedItems, QStringList());
    if (save())
        emit statusMessage(tr("已调整音乐列表顺序"));
    return true;
}

/// @brief 影视列表拖拽：以整部剧/未分组条目为实体重排。
/// @param rows 选中的全部源行（已按整组展开）。
/// @param groupKeys 选中的分组键。
/// @param targetRow 目标实体中的任一行；-1 表示追加到末尾。
/// @param after true 插到目标实体之后，false 插到之前。
bool PlaylistController::reorderVideoSelection(const QVector<int> &rows,
                                               const QStringList &groupKeys, int targetRow,
                                               bool after)
{
    struct Entity {
        QString key;
        QVector<int> rows;
    };

    PlaylistModel *model = m_videoModel;
    if (rows.isEmpty())
        return false;

    // 按树模型同样的规则生成顶层实体：同一分组键且至少 2 集折叠成
    // 一个实体，其余是独立条目。分组行内部顺序保持源顺序。
    QHash<QString, int> counts;
    for (int row = 0; row < model->rowCount(); ++row) {
        const QString key = PlaylistTreeModel::groupKeyForItem(model->itemAt(row));
        if (!key.isEmpty())
            ++counts[key];
    }

    QVector<Entity> entities;
    QSet<QString> built;
    for (int row = 0; row < model->rowCount(); ++row) {
        const MediaItem item = model->itemAt(row);
        const QString key = PlaylistTreeModel::groupKeyForItem(item);
        if (!key.isEmpty() && counts.value(key) >= 2) {
            if (built.contains(key))
                continue;
            built.insert(key);
            Entity entity;
            entity.key = key;
            for (int candidate = 0; candidate < model->rowCount(); ++candidate) {
                if (PlaylistTreeModel::groupKeyForItem(model->itemAt(candidate)) == key)
                    entity.rows.append(candidate);
            }
            entities.append(entity);
        } else {
            Entity entity;
            entity.rows.append(row);
            entities.append(entity);
        }
    }

    QSet<int> selectedRows;
    for (int row : rows)
        selectedRows.insert(row);
    QSet<QString> selectedKeys;
    for (const QString &key : groupKeys)
        selectedKeys.insert(key);

    QVector<Entity> moving;
    QVector<Entity> remaining;
    for (const Entity &entity : std::as_const(entities)) {
        const bool selected =
            (!entity.key.isEmpty() && selectedKeys.contains(entity.key))
            || (entity.key.isEmpty() && !entity.rows.isEmpty()
                && selectedRows.contains(entity.rows.first()));
        if (selected)
            moving.append(entity);
        else
            remaining.append(entity);
    }
    if (moving.isEmpty())
        return false;

    // 目标就是被拖动实体时不产生变化，避免拖到自身旁边导致整组跳动。
    for (const Entity &entity : std::as_const(moving)) {
        if (targetRow >= 0 && entity.rows.contains(targetRow))
            return false;
    }

    int insertAt = remaining.size();
    if (targetRow >= 0) {
        for (int i = 0; i < remaining.size(); ++i) {
            if (remaining.at(i).rows.contains(targetRow)) {
                insertAt = after ? i + 1 : i;
                break;
            }
        }
    }
    for (int i = 0; i < moving.size(); ++i)
        remaining.insert(insertAt + i, moving.at(i));

    QVector<int> order;
    order.reserve(model->rowCount());
    for (const Entity &entity : std::as_const(remaining)) {
        for (int row : entity.rows)
            order.append(row);
    }

    // 保存选中描述：分组用 key 恢复剧头，未分组条目用身份恢复。
    QSet<int> movingGroupRows;
    for (int row : std::as_const(rows)) {
        const MediaItem item = model->itemAt(row);
        const QString groupKey = PlaylistTreeModel::groupKeyForItem(item);
        if (!groupKey.isEmpty() && selectedKeys.contains(groupKey))
            movingGroupRows.insert(row);
    }
    QVector<MediaItem> selectedLeaves;
    for (int row : std::as_const(rows)) {
        if (!movingGroupRows.contains(row))
            selectedLeaves.append(model->itemAt(row));
    }

    const bool playingThis = m_player->playlist() == model && m_player->hasCurrentItem();
    const MediaItem playing = playingThis ? m_player->currentItem() : MediaItem();

    if (!model->reorderRows(order))
        return false;

    if (playingThis) {
        const int newRow = model->indexOf(playing);
        if (newRow >= 0)
            m_player->onPlaylistRowsReordered(newRow);
    }
    restoreSelection(MediaType::Video, selectedLeaves, groupKeys);
    if (save())
        emit statusMessage(tr("已调整影视列表顺序"));
    return true;
}

/// @brief 重排后按身份恢复选中；模型 reset 后 QModelIndex 已全部失效。
void PlaylistController::restoreSelection(MediaType type, const QVector<MediaItem> &items,
                                          const QStringList &groupKeys)
{
    QAbstractItemView *view = type == MediaType::Video
                                  ? static_cast<QAbstractItemView *>(m_ui.videoView)
                                  : static_cast<QAbstractItemView *>(m_ui.musicView);
    PlaylistModel *model = modelFor(type);
    QItemSelectionModel *selection = view != nullptr ? view->selectionModel() : nullptr;
    if (selection == nullptr)
        return;

    view->clearSelection();
    QModelIndex first;
    for (const MediaItem &item : items) {
        const int row = model->indexOf(item);
        if (row < 0)
            continue;
        const QModelIndex index = type == MediaType::Video
                                      ? m_videoTreeModel->indexForSourceRow(row)
                                      : model->index(row);
        if (!index.isValid())
            continue;
        selection->select(index, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        if (!first.isValid())
            first = index;
    }
    for (const QString &key : groupKeys) {
        const QModelIndex index = m_videoTreeModel->indexForGroup(key);
        if (!index.isValid())
            continue;
        selection->select(index, QItemSelectionModel::Select | QItemSelectionModel::Rows);
        if (!first.isValid())
            first = index;
    }
    if (first.isValid())
        selection->setCurrentIndex(first, QItemSelectionModel::NoUpdate);
}

/// @brief 退出前把临时条目的播放缓存与歌词缓存交给后台清理。
/// @return 已投递到后台的条目数。
/// @note 临时条目只存在内存模型，保存时会被 persistentItems() 过滤，
///       因此退出后不可能再命中它的磁盘缓存；必须清掉，否则每次试听都会在
///       Data/media-cache 与 Data/lyrics-cache 留下孤儿。
///       这里不再在界面线程递归删：关窗时同步删整集分片目录会让最后一帧
///       停住好几秒。改为每种目录各投一次后台任务，只做一轮尝试；进程退出前
///       CacheIoService::shutdown() 会先排空队列再停线程，删不掉的（句柄还在）
///       留给下次启动，不会为了等重试间隔拖住关窗。
int PlaylistController::cleanupPreviewCaches()
{
    int queued = 0;
    const MediaType types[] = {MediaType::Music, MediaType::Video};
    for (MediaType type : types) {
        PlaylistModel *model = modelFor(type);
        if (model == nullptr)
            continue;

        for (int row = 0; row < model->rowCount(); ++row) {
            const MediaItem item = model->itemAt(row);
            if (!item.previewOnly)
                continue;

            // 先放开播放器对缓存文件的句柄，否则后台第一轮删除必然失败。
            m_player->releaseStreamCacheForItem(item);
            CacheIoService::instance()->removeCaches(
                QStringLiteral("exit:preview:") + item.displayName(), QString(), item, true,
                1, 0);
            ++queued;
        }
    }
    return queued;
}

/// @brief 停止播放后清理条目的歌词缓存与播放缓存，文件被占用时重试。
/// @param item 被删除的媒体条目。
/// @note 影视条目的删除会递归清掉整集分片目录，负载重且在 Windows 上常因
///       播放器仍持有句柄而失败；重试链交给 CacheIoService 在后台线程跑
///       （500ms × 10 次），界面线程不再被删除和等待拖住。
///       歌词缓存也一并交给后台：旧实现在界面线程同步删歌词，为找孤儿要给
///       1001 个候选位各做两次存在性探测，删十来条就是上万次系统调用，
///       正是批量删除卡五秒的来源。
void PlaylistController::removeCacheAfterPlayback(const MediaItem &item)
{
    // 连续删多个条目时只投递请求，不在界面线程做任何磁盘探测；请求 id 里带
    // 条目名称只是给失败日志用，真正的完成判定仍是后台回报的 ok。
    CacheIoService::instance()->removeCaches(
        QStringLiteral("playlist:") + item.displayName(), QString(), item, true, 10, 500);
}

/// @brief 批量删除选中条目：先释放播放器与缓存句柄，从后往前删，
/// 最后只落盘一次。
void PlaylistController::removeSelectedRows(MediaType type)
{
    const QVector<int> rows = selectedSourceRows(type);
    if (rows.isEmpty()) {
        emit statusMessage(tr("请先选择要移除的条目"));
        return;
    }
    removeRowsBatch(type, rows);
}

/// @brief 批量移除一组源行。
/// @param type 列表类型。
/// @param rows 源行集合；内部会去重并从后往前删除。
void PlaylistController::removeRowsBatch(MediaType type, QVector<int> rows)
{
    PlaylistModel *model = modelFor(type);
    if (model == nullptr || rows.isEmpty())
        return;

    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

    QVector<MediaItem> removedItems;
    removedItems.reserve(rows.size());
    bool removingCurrent = false;
    const int currentRow =
        m_player->playlist() == model ? m_player->currentRow() : -1;
    int firstRemoved = rows.first();
    for (int row : std::as_const(rows)) {
        if (row < 0 || row >= model->rowCount())
            continue;
        const MediaItem item = model->itemAt(row);
        if (!item.isValid())
            continue;
        removedItems.append(item);
        if (row == currentRow)
            removingCurrent = true;
    }
    if (removedItems.isEmpty())
        return;

    // 分组大小必须在删除前取：删到只剩 1 集时树模型会散组，
    // 删除后再查就无法判断这次是不是删掉了整部剧。
    const QString removedCollectionKey = PlaylistTreeModel::groupKeyForItem(removedItems.first());
    const int removedCollectionSize =
        type == MediaType::Video && !removedCollectionKey.isEmpty() && m_videoTreeModel != nullptr
            ? m_videoTreeModel->sourceRowsForGroup(removedCollectionKey).size()
            : 0;

    // 删除是不可撤销的：先让用户确认，并说明只会清理播放缓存，不会删除
    // 已经下载到本地的文件。整组删除时明确说“整部剧”，避免误以为只删一集。
    QString confirmText;
    const bool removingWholeCollection =
        removedCollectionSize > 0 && removedCollectionSize == removedItems.size();
    if (removingWholeCollection) {
        const QString name = removedItems.first().collectionTitle.trimmed().isEmpty()
                                 ? removedItems.first().title
                                 : removedItems.first().collectionTitle.trimmed();
        confirmText = tr("将从列表中移除整部剧《%1》，共 %2 集。\n"
                         "对应的播放缓存会一起清理，已下载到本地的文件不会删除。\n\n"
                         "确定继续？")
                          .arg(name)
                          .arg(removedItems.size());
    } else if (removedItems.size() == 1) {
        confirmText = tr("将从列表中移除“%1”。\n"
                         "对应的播放缓存会一起清理，已下载到本地的文件不会删除。\n\n"
                         "确定继续？")
                          .arg(removedItems.first().displayName());
    } else {
        confirmText = tr("将从列表中移除选中的 %1 个条目。\n"
                         "对应的播放缓存会一起清理，已下载到本地的文件不会删除。\n\n"
                         "确定继续？")
                          .arg(removedItems.size());
    }
    QWidget *dialogParent = m_ui.tabs != nullptr ? m_ui.tabs->window() : nullptr;
    if (m_confirmDestructive
        && QMessageBox::question(dialogParent, tr("移除列表条目"), confirmText,
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes) {
        return;
    }

    // 删行前先通知窗口取消这些条目的 HLS 缓存构建：构建器还在写分片时
    // 删目录会留下残缺/孤儿目录，且续传现场已失效，下次播放可能花屏。
    emit itemsRemoving(removedItems);

    // 从后往前删，前面行号不会因后面的删除而移动。
    for (int i = rows.size() - 1; i >= 0; --i) {
        const int row = rows.at(i);
        const MediaItem item = model->itemAt(row);
        if (!item.isValid())
            continue;
        if (!model->removeRow(row))
            continue;
        if (m_player->playlist() == model)
            m_player->onPlaylistRowRemoved(row);
        // 播放器停止/清源后，代理线程可能仍为拖动保留缓存文件句柄；
        // 先请求释放，后面的删除重试才能真正删掉 Windows 上被占用的文件。
        m_player->releaseStreamCacheForItem(item);
        removeCacheAfterPlayback(item);
    }

    if (removingCurrent)
        emit playbackInvalidated();

    // 删完把选中落到原位置附近的剩余行，避免列表看起来“没有选中任何东西”。
    if (!model->isEmpty()) {
        const int next = qBound(0, firstRemoved, model->size() - 1);
        selectSourceRow(type, next);
    }

    if (!save())
        return;

    const int count = removedItems.size();
    if (count == 1) {
        emit statusMessage(removingCurrent
                               ? tr("已移除当前播放项：%1").arg(removedItems.first().displayName())
                               : tr("已从列表移除：%1").arg(removedItems.first().displayName()));
        return;
    }

    // 整组删除时优先说“整部剧”，比单纯“移除了 N 个条目”更符合用户操作。
    const QString key = PlaylistTreeModel::groupKeyForItem(removedItems.first());
    const bool sameCollection =
        type == MediaType::Video && !key.isEmpty()
        && std::all_of(removedItems.cbegin(), removedItems.cend(),
                       [&key](const MediaItem &item) {
                           return PlaylistTreeModel::groupKeyForItem(item) == key;
                       });
    if (sameCollection) {
        const QString name = removedItems.first().collectionTitle.trimmed().isEmpty()
                                 ? removedItems.first().title
                                 : removedItems.first().collectionTitle.trimmed();
        if (removedCollectionSize > 0 && removedCollectionSize == count) {
            emit statusMessage(tr("已从列表移除整部剧：%1（%2 集）").arg(name).arg(count));
        } else {
            emit statusMessage(tr("已从列表移除《%1》的 %2 集").arg(name).arg(count));
        }
        return;
    }
    emit statusMessage(tr("已从列表移除 %1 个条目").arg(count));
}

/// @brief 把当前选中条目提交下载。
/// @param type 列表类型。
/// @param missingOnly 只提交还没有本地副本的条目；本地条目始终跳过，
///        该参数用于区分“只下缺失集”入口与普通批量下载的文案。
/// @note 视频分组按剧提交给整组下载队列，保持同一目录；未分组条目逐条提交。
void PlaylistController::downloadSelectedItems(MediaType type, bool missingOnly)
{
    PlaylistModel *model = modelFor(type);
    const QVector<int> rows = selectedSourceRows(type);
    if (model == nullptr || rows.isEmpty()) {
        emit statusMessage(tr("请先选择要下载的条目"));
        return;
    }

    int submitted = 0;
    int localSkipped = 0;
    QSet<QString> seen;
    QHash<QString, QVector<MediaItem>> collections;
    QStringList collectionOrder;
    QVector<MediaItem> singles;

    for (int row : std::as_const(rows)) {
        const MediaItem item = model->itemAt(row);
        if (!item.isValid())
            continue;
        const QString identity = mediaIdentity(item);
        if (seen.contains(identity))
            continue;
        seen.insert(identity);
        if (!item.online) {
            ++localSkipped;
            continue;
        }
        ++submitted;
        const QString groupKey = PlaylistTreeModel::groupKeyForItem(item);
        if (type == MediaType::Video && !groupKey.isEmpty()) {
            if (!collections.contains(groupKey))
                collectionOrder.append(groupKey);
            collections[groupKey].append(item);
        } else {
            singles.append(item);
        }
    }

    for (const QString &key : std::as_const(collectionOrder))
        emit downloadCollectionRequested(collections.value(key));
    for (const MediaItem &item : std::as_const(singles))
        emit downloadRequested(item);

    if (submitted == 0) {
        emit statusMessage(localSkipped > 0
                               ? tr("选中的 %1 个条目都已有本地副本，没有缺失集需要下载")
                                     .arg(localSkipped)
                               : tr("选中的条目没有可下载的在线地址"));
        return;
    }
    if (localSkipped > 0) {
        emit statusMessage(tr("已提交 %1 个下载任务；%2 个已有本地副本的条目已跳过")
                               .arg(submitted)
                               .arg(localSkipped));
    } else {
        emit statusMessage(missingOnly ? tr("已提交 %1 个缺失集下载任务").arg(submitted)
                                       : tr("已提交 %1 个下载任务").arg(submitted));
    }
}

/// @brief 清空整个列表，并同步释放句柄、删除全部条目缓存。
/// @param type 列表类型。
/// @note 正在播放的列表必须先停播并清空 source，再解除模型绑定，
///       否则 QMediaPlayer 持有缓存文件句柄会导致后续删除失败。
void PlaylistController::clearPlaylist(MediaType type)
{
    PlaylistModel *model = modelFor(type);
    if (model->isEmpty())
        return;

    // 清空列表会把模型里所有条目一次性移除，并清理各自播放缓存；
    // 这是不可撤销操作，必须先确认，且明确已下载文件不受影响。
    const QString listName = type == MediaType::Video ? tr("视频列表") : tr("音乐列表");
    QWidget *dialogParent = m_ui.tabs != nullptr ? m_ui.tabs->window() : nullptr;
    if (m_confirmDestructive
        && QMessageBox::question(
               dialogParent, tr("清空%1").arg(listName),
               tr("将清空%1中的 %2 个条目，并清理对应的播放缓存。\n"
                  "已经下载到本地的文件不会删除。\n\n确定继续？")
                   .arg(listName)
                   .arg(model->rowCount()),
               QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes) {
        return;
    }

    QVector<MediaItem> removedItems;
    removedItems.reserve(model->rowCount());
    for (int row = 0; row < model->rowCount(); ++row)
        removedItems.append(model->itemAt(row));

    if (m_player->playlist() == model) {
        // 仅 stop 不会释放 QMediaPlayer 持有的本地缓存文件句柄，Windows 上
        // 会导致清空列表后的缓存删除连续失败；按删除当前行的同一路径先停播
        // 并清空 source，再解除模型绑定。
        const int currentRow = m_player->currentRow();
        if (currentRow >= 0)
            m_player->onPlaylistRowRemoved(currentRow);
        else
            m_player->stop();
        m_player->setPlaylist(nullptr);
        emit playbackInvalidated();
    }

    for (const MediaItem &item : std::as_const(removedItems))
        m_player->releaseStreamCacheForItem(item);

    model->clear();
    for (const MediaItem &item : std::as_const(removedItems))
        removeCacheAfterPlayback(item);

    if (save())
        emit statusMessage(tr("已清空列表"));
}

/// @brief 弹出列表右键菜单：重试保存、播放、试听转正式、删除、清空、导入本地文件。
/// @param type 列表类型。
/// @param view 触发菜单的视图。
/// @param model 该视图对应的模型。
/// @param pos 视口内点击位置。
void PlaylistController::showContextMenu(MediaType type, QAbstractItemView *view,
                                         PlaylistModel *model, const QPoint &pos)
{
    const QModelIndex index = view->indexAt(pos);

    // 右键未选中行时先把它设为唯一选中；右键已在多选中的行则保留整组选择，
    // 否则“移除选中”会只删当前行，和用户看到的蓝底多选不一致。
    if (index.isValid() && view->selectionModel() != nullptr
        && !view->selectionModel()->isSelected(index)) {
        view->selectionModel()->select(index, QItemSelectionModel::ClearAndSelect
                                                  | QItemSelectionModel::Rows);
        view->setCurrentIndex(index);
    }

    const bool isVideoGroup =
        type == MediaType::Video && m_videoTreeModel != nullptr
        && m_videoTreeModel->isGroup(index);
    const QString selectedGroupKey =
        isVideoGroup ? m_videoTreeModel->groupKey(index) : QString();
    const int selectedGroupSize = isVideoGroup ? m_videoTreeModel->groupSize(index) : 0;
    const QVector<int> selectedRows = selectedSourceRows(type);
    const bool massSelection = view->selectionModel() != nullptr
                               && view->selectionModel()->selectedRows(0).size() > 1;
    int onlineSelected = 0;
    for (int row : selectedRows) {
        const MediaItem item = model->itemAt(row);
        if (item.isValid() && item.online)
            ++onlineSelected;
    }

    int missingGroup = 0;
    if (isVideoGroup) {
        const QVector<int> groupRows =
            m_videoTreeModel->sourceRowsForGroup(selectedGroupKey);
        for (int row : groupRows) {
            if (row < 0 || row >= model->rowCount())
                continue;
            if (model->itemAt(row).online)
                ++missingGroup;
        }
    }

    QMenu menu(view);
    // 手动刷新放在菜单最上方：不依赖是否选中条目，用户可随时重新读取磁盘列表。
    QAction *refreshAction = menu.addAction(
        type == MediaType::Music ? tr("刷新音乐列表") : tr("刷新视频列表"));
    refreshAction->setStatusTip(tr("从 Data/playlists.json 重新读取当前列表"));
    menu.addSeparator();
    if (m_dirty) {
        // 保存失败后修改还在，这里给一个明确的恢复入口，而不是让用户重做操作。
        QAction *retryAction = menu.addAction(tr("重试保存播放列表（未保存）"));
        connect(retryAction, &QAction::triggered, this, &PlaylistController::retrySave);
        menu.addSeparator();
    }
    QAction *playAction = nullptr;
    QAction *downloadAction = nullptr;
    QAction *downloadCollectionAction = nullptr;
    QAction *downloadMissingCollectionAction = nullptr;
    QAction *downloadSelectionAction = nullptr;
    QAction *savePreviewAction = nullptr;
    QAction *removeAction = nullptr;
    QAction *removeSelectionAction = nullptr;
    MediaItem selectedItem;
    const int selectedRow = sourceRowForIndex(type, index);
    if (massSelection) {
        if (onlineSelected > 0) {
            downloadSelectionAction = menu.addAction(
                type == MediaType::Video
                    ? tr("只下缺失集（%1 集）").arg(onlineSelected)
                    : tr("仅下未下载条目（%1 首）").arg(onlineSelected));
        }
        removeSelectionAction = menu.addAction(tr("移除选中（%1 个条目）").arg(selectedRows.size()));
        menu.addSeparator();
    } else if (index.isValid()) {
        selectedItem = model->itemAt(selectedRow);
        if (!isVideoGroup && selectedItem.previewOnly) {
            savePreviewAction = menu.addAction(tr("保存到播放列表（临时条目）"));
            menu.addSeparator();
        }
        // 分组节点右键下载整部剧；单条下载只对“还没有本地副本”的
        // 网络直链和试听条目出现。
        if (isVideoGroup) {
            downloadCollectionAction = menu.addAction(tr("下载全集到本地"));
            if (missingGroup > 0) {
                // 只提交 online 的剧集，已下载到本地的不再重复入队。
                downloadMissingCollectionAction =
                    menu.addAction(tr("只下缺失集（%1 / %2 集）")
                                       .arg(missingGroup)
                                       .arg(selectedGroupSize));
            }
        } else if (selectedItem.online) {
            downloadAction = menu.addAction(tr("下载到本地…"));
            menu.addSeparator();
        }
        // 集合行不再提供“播放第 1 集”，避免用户误以为只处理第一集；
        // 单击剧头仍是展开/收起，双击剧头也不再触发播放。
        if (!isVideoGroup)
            playAction = menu.addAction(tr("播放"));
        removeAction = menu.addAction(
            isVideoGroup ? tr("移除整部剧（共 %1 集）").arg(selectedGroupSize)
                         : tr("从列表移除"));
        menu.addSeparator();
    }
    QAction *clearAction = menu.addAction(tr("清空列表"));
    clearAction->setEnabled(!model->isEmpty());
    menu.addSeparator();

    // 菜单跟着当前列表走：音乐列表只给音乐入口，视频列表只给视频入口
    QAction *addLocalAction = menu.addAction(type == MediaType::Music ? tr("加载本地音乐…")
                                                                     : tr("加载本地视频…"));
    QAction *addLocalFolderAction = nullptr;
    if (type == MediaType::Video)
        addLocalFolderAction = menu.addAction(tr("加载本地影视文件夹…"));

    QAction *chosen = menu.exec(view->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    // menu.exec 会开嵌套事件循环，期间下载完成、自动刷新等都可能改动模型；
    // 原先缓存的 index/selectedItem 可能已指向别的条目或越界，必须按身份重新定位。
    // 下载完成会把条目从“在线 web/url 身份”改成“本地 file 身份”，此时原身份
    // 必然找不到；再用稳定的标题/歌手/类型在唯一匹配项上兜底。
    auto rowForSelection = [model, &selectedItem, selectedRow]() -> int {
        if (!selectedItem.isValid())
            return -1;
        const QString identity = mediaIdentity(selectedItem);
        for (int row = 0; row < model->rowCount(); ++row) {
            if (mediaIdentity(model->itemAt(row)) == identity)
                return row;
        }
        auto looksSame = [](const MediaItem &a, const MediaItem &b) {
            return a.type == b.type && a.title == b.title && a.artist == b.artist;
        };
        if (selectedRow >= 0 && selectedRow < model->rowCount()) {
            const MediaItem current = model->itemAt(selectedRow);
            // 只在“原来在线、现在已变成本地”这一种身份切换上接受原行。
            if (selectedItem.online && !current.online && looksSame(current, selectedItem))
                return selectedRow;
        }
        int candidate = -1;
        for (int row = 0; row < model->rowCount(); ++row) {
            const MediaItem current = model->itemAt(row);
            if (!looksSame(current, selectedItem))
                continue;
            if (candidate >= 0)
                return -1; // 同标题同歌手有多条，无法确定用户当初选的是哪条
            candidate = row;
        }
        return candidate;
    };

    if (chosen == refreshAction) {
        // 刷新会重读磁盘并重建模型，菜单打开前缓存的行号/条目全部失效；
        // 这里直接返回，不进入后续按身份重定位的分支。
        refreshPlaylist(type);
        return;
    } else if (chosen == downloadSelectionAction) {
        downloadSelectedItems(type, true);
    } else if (chosen == removeSelectionAction) {
        removeSelectedRows(type);
    } else if (chosen == downloadMissingCollectionAction) {
        // 菜单打开期间下载可能已完成；按分组 key 重新取当前剧集，只保留在线条目。
        const QVector<int> rows = m_videoTreeModel->sourceRowsForGroup(selectedGroupKey);
        QVector<MediaItem> items;
        items.reserve(rows.size());
        for (int row : rows) {
            if (row >= 0 && row < model->rowCount()) {
                const MediaItem item = model->itemAt(row);
                if (item.online)
                    items.append(item);
            }
        }
        if (items.isEmpty())
            emit statusMessage(tr("该剧集没有缺失集需要下载"));
        else
            emit downloadCollectionRequested(items);
    } else if (chosen == downloadCollectionAction) {
        // 树在菜单打开期间可能因下载完成而重建，按分组 key 重新取一次当前剧集，
        // 不能沿用点击时的行号快照。
        const QVector<int> rows = m_videoTreeModel->sourceRowsForGroup(selectedGroupKey);
        QVector<MediaItem> items;
        items.reserve(rows.size());
        for (int row : rows) {
            if (row >= 0 && row < model->rowCount())
                items.append(model->itemAt(row));
        }
        if (items.isEmpty())
            emit statusMessage(tr("该剧集已从列表移除"));
        else
            emit downloadCollectionRequested(items);
    } else if (chosen == downloadAction) {
        // 菜单打开期间下载可能已完成，把该条目改成在线→本地；不能再用
        // 菜单打开前缓存的 selectedItem 按旧网络地址重复下载。
        const int row = rowForSelection();
        if (row < 0) {
            emit statusMessage(tr("该条目已从列表移除"));
        } else {
            const MediaItem current = model->itemAt(row);
            if (!current.online) {
                emit statusMessage(tr("该条目已经是本地文件，无需再次下载"));
            } else {
                emit downloadRequested(current);
            }
        }
    } else if (chosen == playAction) {
        const int row = rowForSelection();
        if (row >= 0)
            playRow(type, row);
        else
            emit statusMessage(tr("该条目已从列表移除"));
    } else if (chosen == savePreviewAction) {
        const int row = rowForSelection();
        if (row >= 0)
            promotePreviewRow(type, row);
        else
            emit statusMessage(tr("该条目已从列表移除"));
    } else if (chosen == removeAction) {
        if (isVideoGroup) {
            // 分组节点删除整部剧；key 在菜单打开期间保持稳定，树重建后仍能定位。
            const QVector<int> rows = m_videoTreeModel->sourceRowsForGroup(selectedGroupKey);
            if (rows.isEmpty())
                emit statusMessage(tr("该剧集已从列表移除"));
            else
                removeRowsBatch(type, rows);
            return;
        }
        const int row = rowForSelection();
        if (row >= 0)
            removeRowsBatch(type, {row});
        else
            emit statusMessage(tr("该条目已从列表移除"));
    } else if (chosen == clearAction) {
        clearPlaylist(type);
    } else if (chosen == addLocalAction) {
        chooseLocalFiles(type);
    } else if (chosen == addLocalFolderAction) {
        chooseLocalFolder(type);
    }
}

/// @brief 播放指定列表的指定行。
void PlaylistController::playRow(MediaType type, int row)
{
    m_player->setPlaylist(modelFor(type));
    m_player->playRow(row);
}
