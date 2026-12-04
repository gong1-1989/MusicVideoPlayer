#ifndef SEARCHPANELCONTROLLER_H
#define SEARCHPANELCONTROLLER_H

#include "media/MediaItem.h"
#include "net/SearchQuery.h"

#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVector>

class PlaylistModel;
class SearchCoordinator;
class SourceRegistry;
class HttpClient;
class NeteasePlaylistResolver;
class QComboBox;
class QEvent;
class QLabel;
class QLineEdit;
class QListView;
class QListWidget;
class QListWidgetItem;
class QModelIndex;
class QPoint;
class QPushButton;
class QStyledItemDelegate;
class QTimer;
class QUrl;
class QWidget;

/// 搜索面板依赖的控件集合：只暴露搜索区自己的控件，不把整个 MainWindow.ui 传进来。
struct SearchPanelUi
{
    QListView *list = nullptr;
    QLineEdit *edit = nullptr;
    /// 搜索框后的范围选择：全部 / 音乐 / 影视；决定本次请求发给哪些源。
    QComboBox *scopeCombo = nullptr;
    QPushButton *searchButton = nullptr;
    QWidget *pager = nullptr;
    QPushButton *prevButton = nullptr;
    QPushButton *nextButton = nullptr;
    QLabel *titleLabel = nullptr;
    /// 页码输入框：平时只读显示“当前 / 总页数”，点击后切到可编辑并回车跳转。
    QLineEdit *pageEdit = nullptr;
    QLabel *pageInfoLabel = nullptr;
    /// 搜索框下方的历史/热门联想列表，作为搜索窗子控件内嵌显示
    QListWidget *suggestList = nullptr;
    /// 筛选行的固定宿主容器：避免按布局索引插入，增删标题/品牌行时不会错位
    QWidget *filterHost = nullptr;
    /// 左侧搜索栏容器：用于联想列表定位与边缘面板显隐；筛选控件宿主请用 filterHost
    QWidget *sidebar = nullptr;
};

/// 搜索面板：发起/取消搜索、增量结果、分页、结果右键菜单。
/// 播放、加入播放列表、下载仍由 MainWindow 处理，这里只发请求，避免控制器反向依赖窗口。
class SearchPanelController : public QObject
{
    Q_OBJECT

public:
    SearchPanelController(SearchCoordinator *coordinator, SourceRegistry *registry,
                          HttpClient *http, const SearchPanelUi &ui,
                          QObject *parent = nullptr);

public slots:
    void toggleSearch();
    void cancelSearch();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

signals:
    void statusMessage(const QString &text);
    void mediaActivated(const MediaItem &item);
    /// 多集结果折叠后一次传入整组条目，播放列表只写盘一次并给出汇总提示。
    void addToPlaylistRequested(const QVector<MediaItem> &items, MediaType type);
    /// 歌单临时试听：整单曲目以 [临时] 条目进入音乐列表，不写入 playlists.json。
    void previewPlaylistRequested(const QVector<MediaItem> &items);
    void downloadRequested(const MediaItem &item);
    /// 整部剧/整张专辑一次传入，由窗口按顺序解析播放页并加入下载队列。
    void downloadCollectionRequested(const QVector<MediaItem> &items);

private:
    void setupUi();
    /// 历史/热门联想、类型/来源/品质筛选、粘贴直链识别
    void setupDiscoveryFeatures();
    void rebuildSuggestions();
    void updateSuggestions(bool showAll = false);
    void updateSuggestionGeometry();
    void hideSuggestions();
    void applySuggestion(QListWidgetItem *item);
    void rememberKeyword(const QString &keyword);
    void applyFilters(bool resetPage = true);
    bool tryHandlePastedLink(const QString &text);
    void handleDirectMediaLink(const QUrl &url);
    void handleWebPageLink(const QUrl &url);
    void applyButtonIcons(bool busy);
    void refreshSourceNames();
    void setAreaVisible(bool visible);
    void showResults(const QVector<MediaItem> &items);
    void applyPage();
    void schedulePageSizeRefresh();
    void refreshPageSize();
    int pageCount() const;
    /// 按 collectionKey 取回折叠行背后的全部剧集；单条结果原样返回。
    QVector<MediaItem> itemsForSearchEntry(const MediaItem &entry) const;
    /// 页码输入框的进入/提交/取消，统一维护只读态与跳转边界。
    void beginPageJump();
    void commitPageJump();
    void cancelPageJump();
    void handleContextMenu(const QPoint &pos);
    void handleActivated(const QModelIndex &index);
    /// 双击歌单行：异步读取 trackIds + 歌曲详情，成功后整单加入音乐列表。
    /// @param previewOnly true 时整单只作为临时试听条目，不写入播放列表。
    void requestPlaylistTracks(const MediaItem &item, bool previewOnly = false);

    SearchCoordinator *m_coordinator = nullptr;
    SourceRegistry *m_registry = nullptr;
    HttpClient *m_http = nullptr;
    SearchPanelUi m_ui;
    PlaylistModel *m_model = nullptr;
    QStyledItemDelegate *m_delegate = nullptr;
    NeteasePlaylistResolver *m_playlistResolver = nullptr;
    /// 当前搜索意图：用于状态栏区分“歌单 N 个 / 影视 N 部”和普通关键词搜索。
    SearchIntent m_lastIntent = SearchIntent::Normal;
    /// 正在解析的歌单 ID，防止用户连续双击同一行重复发请求。
    QSet<QString> m_resolvingPlaylists;
    /// 本次解析完成后走临时试听而不是永久加入的歌单 ID。
    /// 和 m_resolvingPlaylists 分开，是因为同一张歌单的入口语义不能混：
    /// 右键“加入播放列表”必须落盘，右键“临时播放”必须不落盘。
    QSet<QString> m_previewPlaylistIds;
    QComboBox *m_typeFilter = nullptr;
    QComboBox *m_sourceFilter = nullptr;
    QComboBox *m_qualityFilter = nullptr;
    /// 内容版本筛选：完整内容 / 试听 / 电台；空值表示全部。
    QComboBox *m_contentFilter = nullptr;
    /// 结果形态筛选：合集 / 单条；空值表示全部。
    QComboBox *m_collectionFilter = nullptr;
    /// 联想候选词库；不再使用 QCompleter 的原生弹出窗口，避免顶层 popup 抢焦点
    QStringList m_suggestions;
    /// 搜索发起后抑制联想弹层：结果返回时 rebuildSuggestions() 不能再把列表顶出来，
    /// 只有用户重新点进输入框或实际改字后才恢复。
    bool m_suggestionsSuppressed = false;
    /// 网页链接解析的序号：解析是异步的，用户可能已发起新的关键词搜索或
    /// 另一个链接；旧的网页回调必须丢弃，不能覆盖新结果。
    int m_linkParseSerial = 0;

    /// 完整结果留在内存，筛选并折叠多集剧后按页切片
    QVector<MediaItem> m_results;
    /// 当前筛选条件命中的原始条目；折叠行的全部集数从这里展开
    QVector<MediaItem> m_filteredResults;
    /// 搜索列表实际展示的条目：多集剧已折叠成一行
    QVector<MediaItem> m_visibleResults;
    /// 本轮源级诊断摘要，等最终结果一起拼进状态栏，避免被成功消息覆盖
    QString m_searchDiagnostic;
    /// 输入联想防抖：连续敲字只重建/展开一次，避免每次按键都刷列表
    QTimer *m_suggestionTimer = nullptr;
    int m_page = 0;
    /// 页号输入框是否处于手动输入状态；回车/失焦后回到只读显示
    bool m_pageJumpEditing = false;
    /// 每页条数按列表视口高度动态计算，不再从设置/下拉框读取
    int m_pageSize = 20;
    int m_pageSizeSerial = 0;
};

#endif // SEARCHPANELCONTROLLER_H
