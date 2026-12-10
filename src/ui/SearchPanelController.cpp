/// @file SearchPanelController.cpp
/// @brief 独立搜索窗的界面搭建、联想词、结果筛选分页与链接直达处理。
#include "ui/SearchPanelController.h"

#include "core/PlaylistModel.h"
#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "net/NeteasePlaylistResolver.h"
#include "net/SearchCoordinator.h"
#include "net/SourceRegistry.h"
#include "settings/AppSettings.h"
#include "ui/ListMetrics.h"
#include "ui/ThemeManager.h"
#include "ui/UiIcons.h"
#include "util/HeaderPolicy.h"
#include "util/HtmlText.h"
#include "util/Logging.h"
#include "util/MediaExtensions.h"
#include "util/NetworkAddressPolicy.h"
#include "util/PageMediaExtractor.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDesktopServices>
#include <QEvent>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QBoxLayout>
#include <QGridLayout>
#include <QHash>
#include <QHBoxLayout>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcSearchPanel, "mvp.ui.search")
#include <QLoggingCategory>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QModelIndex>
#include <QMouseEvent>
#include <QNetworkReply>
#include <QPainter>
#include <QPointer>
#include <QPoint>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QSignalBlocker>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <utility>

namespace {

/// 搜索结果的三栏绘制：类型图案 | 名称（放不下时悬停滚动） | 来源。
/// 名称与来源各自的可用宽度先算好，来源栏最多占三分之一，免得长站名把名称挤没。
class SearchItemDelegate : public QStyledItemDelegate
{
public:
    explicit SearchItemDelegate(QListView *view)
        : QStyledItemDelegate(view)
        , m_view(view)
    {
        m_timer.setInterval(40);
        // 用 delegate 自己做 context：delegate 是 view 的子对象，view 销毁时
        // 这个连接会随 delegate 一起断开，不会留下捕获 this 的悬空回调。
        QObject::connect(&m_timer, &QTimer::timeout, this, [this] {
            if (m_view != nullptr)
                advance();
        });
        // 40ms 计时只为悬停标题滚动服务；没有悬停/没有溢出时不应该常驻空转。
        m_timer.stop();

        m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_view->setMouseTracking(true);
        m_view->viewport()->setMouseTracking(true);
        m_view->viewport()->installEventFilter(this);
    }

    /// 源名要跟着"搜索源管理"里的改动刷新
    void setSourceNames(const QHash<QString, QString> &names)
    {
        m_sourceNames = names;
        m_view->viewport()->update();
    }

protected:
    bool eventFilter(QObject *object, QEvent *event) override
    {
        if (object == m_view->viewport()) {
            if (event->type() == QEvent::MouseMove) {
                const QPoint pos = static_cast<QMouseEvent *>(event)->position().toPoint();
                const QModelIndex index = m_view->indexAt(pos);
                m_hoveredRow = index.isValid() ? index.row() : -1;
                // 只有真正悬停到某一行时才启动滚动计时，移出/切页立刻停。
                if (m_hoveredRow >= 0) {
                    if (!m_timer.isActive())
                        m_timer.start();
                } else {
                    m_timer.stop();
                }
            } else if (event->type() == QEvent::Leave) {
                m_hoveredRow = -1;
                m_timer.stop();
            } else if (event->type() == QEvent::Hide || event->type() == QEvent::HideToParent) {
                // 切到另一个列表页后不再 40ms 空转；重新显示后等 MouseMove 再启动。
                m_timer.stop();
            }
        }
        return QStyledItemDelegate::eventFilter(object, event);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        opt.text.clear();

        const QWidget *widget = opt.widget;
        QStyle *style = widget != nullptr ? widget->style() : QApplication::style();
        // 背景、悬停、选中态完全交给主题画，文字自己按三栏排
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

        const bool selected = (option.state & QStyle::State_Selected) != 0;
        const QPalette::ColorGroup group =
            (option.state & QStyle::State_Enabled) != 0 ? QPalette::Normal : QPalette::Disabled;
        const QColor textColor =
            opt.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text);
        QColor dimColor = textColor;
        dimColor.setAlpha(160);

        // QSS 给 item 留了 7px 上下内边距，SE_ItemViewItemText 会把可用高度再扣掉，
        // 150% 字体下永远塞不下第二行。这里直接按整行绘制，只留 2px 内缩，
        // 让“标题 + 品质/来源”两行真正放得下。
        const QFontMetrics metrics(opt.font);
        const QString section = index.data(PlaylistModel::GroupRole).toString();
        // 分组标题画在第一行内部，而不是插入伪行：这样不用改分页和双击索引，
        // 也不会出现“组头被当成条目播放”的额外交互分支。组头占一行高度，
        // 行内的标题/来源整体下移，分页跨组时只重复一次组头。
        const int headerHeight = section.isEmpty() ? 0 : metrics.height() + 8;
        if (!section.isEmpty()) {
            painter->save();
            QFont headerFont = opt.font;
            headerFont.setBold(true);
            painter->setFont(headerFont);
            painter->setPen(opt.palette.color(QPalette::Normal, QPalette::Highlight));
            painter->drawText(QRect(option.rect.left() + 8, option.rect.top() + 2,
                                    option.rect.width() - 16, headerHeight - 2),
                              Qt::AlignVCenter | Qt::AlignLeft,
                              metrics.elidedText(section, Qt::ElideRight,
                                                 option.rect.width() - 16));
            painter->restore();
        }
        const QRect inner = option.rect.adjusted(4, 2 + headerHeight, -4, -2);

        const bool isVideo = index.data(PlaylistModel::TypeRole).toInt()
                             == static_cast<int>(MediaType::Video);
        const QString title = index.data(PlaylistModel::TitleRole).toString();
        const QString artist = index.data(PlaylistModel::ArtistRole).toString();
        const QString text = artist.isEmpty() ? title
                                              : title + QStringLiteral(" - ") + artist;
        QString source = m_sourceNames.value(index.data(PlaylistModel::SourceRole).toString());
        if (source.isEmpty())
            source = tr("本地");
        const QString quality = index.data(PlaylistModel::QualityRole).toString();
        // 品质放在来源栏左侧，例如“1080P · 优酷”“无损 · 网易云”。
        const QString sourceText =
            quality.isEmpty() ? source : quality + QStringLiteral(" · ") + source;

        const int iconWidth = 22;
        const int gap = 6;
        const int textLeft = inner.left() + iconWidth + gap;
        const int titleAreaWidth = qMax(0, inner.right() - textLeft + 1);
        // 搜索列表只有一列，品质和来源拼在一行会被名称挤成省略号。
        // 行高够时改成“标题一行、品质·来源一行”，来源可完整显示；
        // 窄行则退回原来的单行三栏布局。
        const int lineHeight = metrics.height();
        const bool twoLine = !sourceText.isEmpty() && titleAreaWidth > 0
                             && inner.height() >= lineHeight * 2 + 4;
        QRect iconRect(inner.left(), inner.top(), iconWidth, inner.height());
        QRect titleRect;
        QRect sourceRect;
        if (twoLine) {
            const int blockTop = inner.top() + (inner.height() - lineHeight * 2) / 2;
            titleRect = QRect(textLeft, blockTop, titleAreaWidth, lineHeight);
            sourceRect = QRect(textLeft, blockTop + lineHeight, titleAreaWidth, lineHeight);
        } else {
            const int sourceWidth =
                qBound(48, metrics.horizontalAdvance(sourceText) + 10,
                       qMax(48, inner.width() / 2));
            titleRect = QRect(textLeft, inner.top(),
                              qMax(0, inner.width() - iconWidth - gap - sourceWidth - gap),
                              inner.height());
            sourceRect = QRect(inner.right() - sourceWidth, inner.top(), sourceWidth,
                               inner.height());
        }

        painter->save();

        // 类型图案：视频三角、音乐音符，颜色取主题强调色
        painter->setPen(opt.palette.color(QPalette::Normal, QPalette::Highlight));
        QFont iconFont = opt.font;
        iconFont.setPointSizeF(qMax(10.0, opt.font.pointSizeF()));
        painter->setFont(iconFont);
        painter->drawText(iconRect, Qt::AlignCenter,
                          isVideo ? QStringLiteral("▶") : QStringLiteral("♪"));

        painter->setFont(opt.font);
        painter->setPen(textColor);
        const bool scrollRow =
            index.row() == m_hoveredRow
            || (m_hoveredRow < 0 && index.row() == m_view->currentIndex().row());
        const int textWidth = metrics.horizontalAdvance(text);
        if (scrollRow && textWidth > titleRect.width()) {
            painter->setClipRect(titleRect);
            const int tailGap = 36;
            const int period = textWidth + tailGap;
            const int offset = m_phase % period;
            painter->drawText(QRect(titleRect.x() - offset, titleRect.y(), textWidth,
                                    titleRect.height()),
                              Qt::AlignVCenter | Qt::AlignLeft, text);
            painter->drawText(QRect(titleRect.x() - offset + period, titleRect.y(), textWidth,
                                    titleRect.height()),
                              Qt::AlignVCenter | Qt::AlignLeft, text);
        } else {
            painter->drawText(titleRect, Qt::AlignVCenter | Qt::AlignLeft,
                              metrics.elidedText(text, Qt::ElideRight, titleRect.width()));
        }

        painter->setPen(dimColor);
        painter->drawText(sourceRect,
                          (twoLine ? Qt::AlignVCenter | Qt::AlignLeft
                                   : Qt::AlignVCenter | Qt::AlignRight),
                          metrics.elidedText(sourceText, Qt::ElideRight, sourceRect.width()));
        painter->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QSize hint = QStyledItemDelegate::sizeHint(option, index);
        // 留出标题 + 品质/来源两行的空间，避免 150% 字体下行高被压成一行。
        const QFontMetrics metrics(option.font);
        hint.setHeight(qMax(hint.height(), metrics.height() * 2 + 10));
        // 组头行比普通行多一行文字高度；QListView 非统一行高时会逐行调用这里。
        if (!index.data(PlaylistModel::GroupRole).toString().isEmpty())
            hint.setHeight(hint.height() + metrics.height() + 8);
        return hint;
    }

private:
    void advance()
    {
        const int row = m_hoveredRow >= 0 ? m_hoveredRow : m_view->currentIndex().row();
        if (row < 0) {
            m_timer.stop();
            return;
        }
        const QModelIndex index = m_view->model() ? m_view->model()->index(row, 0, QModelIndex())
                                                  : QModelIndex();
        if (!index.isValid()) {
            m_timer.stop();
            return;
        }
        const QRect rect = m_view->visualRect(index);
        if (!rect.isValid()) {
            m_timer.stop();
            return;
        }
        // 名称 + 前后两栏的真实宽度，够放就不用动
        const QFontMetrics metrics(m_view->font());
        const QString title = index.data(PlaylistModel::TitleRole).toString();
        const QString artist = index.data(PlaylistModel::ArtistRole).toString();
        const QString text = artist.isEmpty() ? title
                                              : title + QStringLiteral(" - ") + artist;
        // 与 paint() 保持同一套可用宽度：两行布局时来源在下一行，
        // 标题几乎占满整行；单行布局才给右侧来源留位置。组头占用的高度
        // 也要从可绘制区域扣掉，否则悬停滚动会按整行高度误判为“没溢出”。
        const QString section = index.data(PlaylistModel::GroupRole).toString();
        const int headerHeight = section.isEmpty() ? 0 : metrics.height() + 8;
        const QRect inner = rect.adjusted(4, 2 + headerHeight, -4, -2);
        const int iconWidth = 22;
        const int gap = 6;
        const int textLeft = inner.left() + iconWidth + gap;
        const int titleAreaWidth = qMax(0, inner.right() - textLeft + 1);
        const int lineHeight = metrics.height();
        const bool twoLine = inner.height() >= lineHeight * 2 + 4;
        int available = titleAreaWidth;
        if (!twoLine) {
            const QString source = m_sourceNames.value(
                index.data(PlaylistModel::SourceRole).toString(), tr("本地"));
            const QString quality = index.data(PlaylistModel::QualityRole).toString();
            const QString sourceText =
                quality.isEmpty() ? source : quality + QStringLiteral(" · ") + source;
            const int sourceWidth =
                qBound(48, metrics.horizontalAdvance(sourceText) + 10,
                       qMax(48, inner.width() / 2));
            available = qMax(0, inner.width() - iconWidth - gap - sourceWidth - gap);
        }
        if (metrics.horizontalAdvance(text) <= available) {
            // 没有溢出就没有滚动需求，停掉计时器，避免列表静止时持续唤醒事件循环。
            m_timer.stop();
            return;
        }

        m_phase += 2;
        if (m_phase > 100000)
            m_phase = 0;
        m_view->viewport()->update(rect);
    }

    QListView *m_view;
    QTimer m_timer;
    QHash<QString, QString> m_sourceNames;
    int m_hoveredRow = -1;
    int m_phase = 0;
};

/// 粘贴链接识别的常用媒体后缀：命中就直接当直链，不再发多源搜索。
bool isDirectMediaPath(const QString &path)
{
    return MediaExtensions::isDirectLinkSuffix(MediaExtensions::suffixFromPath(path));
}

bool looksLikeHttpUrl(const QString &text)
{
    return NetworkAddressPolicy::isHttpMediaUrl(QUrl(text));
}

QString directMediaTitle(const QUrl &url)
{
    QString name = QUrl::fromPercentEncoding(url.fileName().toUtf8());
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0)
        name = name.left(dot);
    if (name.isEmpty())
        name = QObject::tr("网络直链");
    return name;
}

/// 网页播放页解析统一走 PageMediaExtractor：这里只处理用户粘贴的链接，
/// 和配置源播放时的解析保持同一套匹配规则，避免两处结果不一致。
QString pageTitle(const QString &html)
{
    const QRegularExpression re(QStringLiteral("<title[^>]*>([^<]{1,120})</title>"),
                                QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = re.match(html);
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

/// 把同一次剧集解析出的多条结果折叠成一行展示。
/// 原始条目仍保留在控制器里，右键加入列表时按 collectionKey 展开全部集数；
/// 这里只改展示副本的标题/计数，不回写搜索结果，避免丢失真实播放地址。
QVector<MediaItem> collapseSearchCollections(const QVector<MediaItem> &items)
{
    QVector<MediaItem> rows;
    rows.reserve(items.size());
    QHash<QString, int> rowIndexByKey;
    QHash<QString, int> countByKey;

    for (const MediaItem &original : items) {
        if (original.collectionKey.isEmpty()) {
            rows.append(original);
            continue;
        }
        ++countByKey[original.collectionKey];
        const auto existing = rowIndexByKey.constFind(original.collectionKey);
        if (existing == rowIndexByKey.cend()) {
            rowIndexByKey.insert(original.collectionKey, rows.size());
            rows.append(original);
        }
    }

    const QString countSuffix =
        QCoreApplication::translate("SearchPanelController", "（共 %1 集）");
    for (MediaItem &row : rows) {
        if (row.collectionKey.isEmpty())
            continue;
        const int count = countByKey.value(row.collectionKey);
        row.collectionSize = count;
        if (count <= 1)
            continue;
        const QString baseTitle =
            row.collectionTitle.isEmpty() ? row.title : row.collectionTitle;
        row.title = baseTitle + countSuffix.arg(count);
        // 折叠行代表整部剧，不再拼第一集的演员/歌手，否则标题会混入单集信息。
        row.artist.clear();
    }
    return rows;
}

/// 统计影视结果的行数：多集剧按一部计，单条结果各计一个。
int countVideoEntries(const QVector<MediaItem> &items)
{
    QSet<QString> collections;
    int singles = 0;
    for (const MediaItem &item : items) {
        if (item.type != MediaType::Video)
            continue;
        if (item.collectionKey.isEmpty())
            ++singles;
        else
            collections.insert(item.collectionKey);
    }
    return singles + collections.size();
}

} // namespace

/// @brief 构造搜索面板控制器并搭建界面。
/// @param coordinator 搜索协调器，聚合多个搜索源。
/// @param registry 搜索源注册表，用于来源名与凭据。
/// @param http 共享 HTTP 客户端，网页链接解析用。
/// @param ui 搜索窗控件集合。
/// @param parent 父对象。
SearchPanelController::SearchPanelController(SearchCoordinator *coordinator,
                                             SourceRegistry *registry, HttpClient *http,
                                             const SearchPanelUi &ui,
                                             QObject *parent)
    : QObject(parent)
    , m_coordinator(coordinator)
    , m_registry(registry)
    , m_http(http)
    , m_ui(ui)
{
    Q_ASSERT(m_coordinator != nullptr);
    Q_ASSERT(m_ui.list != nullptr);
    MVP_LOG_INFO(lcSearchPanel) << "初始化搜索面板";
    setupUi();
    setupDiscoveryFeatures();
    m_playlistResolver = new NeteasePlaylistResolver(m_http, this);
    connect(m_playlistResolver, &NeteasePlaylistResolver::tracksReady, this,
            [this](const QString &, const QString &playlistId,
                   const QVector<MediaItem> &items, int skipped, const QString &error) {
                m_resolvingPlaylists.remove(playlistId);
                const bool previewOnly = m_previewPlaylistIds.remove(playlistId);
                if (!error.isEmpty()) {
                    emit statusMessage(error);
                    return;
                }
                if (previewOnly) {
                    // 临时试听入口不落盘；首曲起播与状态提示由
                    // PlaylistController::previewPlaylist() 统一给出，避免两条消息互相覆盖。
                    emit previewPlaylistRequested(items);
                    return;
                }
                emit addToPlaylistRequested(items, MediaType::Music);
                if (skipped > 0) {
                    emit statusMessage(tr("已加入 %1 首歌曲，跳过 %2 首付费/无版权曲目")
                                           .arg(items.size())
                                           .arg(skipped));
                } else {
                    emit statusMessage(tr("已加入歌单的 %1 首歌曲").arg(items.size()));
                }
            });
}

/// @brief 初始化结果列表模型、委托、事件过滤和主题响应。
void SearchPanelController::setupUi()
{
    m_model = new PlaylistModel(this);
    m_ui.list->setModel(m_model);
    m_ui.list->setContextMenuPolicy(Qt::CustomContextMenu);

    auto *delegate = new SearchItemDelegate(m_ui.list);
    m_delegate = delegate;
    m_ui.list->setItemDelegate(delegate);

    // 每页条数不再是固定配置：由 applyPage/refreshPageSize 按列表实际可见高度计算。
    m_pageSize = 20;

    // 还没搜索过：整块搜索列表先折叠起来，省下高度给播放列表
    setAreaVisible(false);

    m_ui.list->viewport()->installEventFilter(this);
    m_ui.edit->installEventFilter(this);
    // 页码框平时只读；点击时切到编辑态并全选当前页号，回车提交、Esc/失焦还原。
    if (m_ui.pageEdit != nullptr) {
        m_ui.pageEdit->setReadOnly(true);
        m_ui.pageEdit->installEventFilter(this);
    }
    // 字体缩放会改变行高，主题重新应用后要重新算一页能放几行。
    connect(&ThemeManager::instance(), &ThemeManager::themeChanged, this,
            [this](const ThemeInfo &) {
                applyButtonIcons(m_coordinator != nullptr && m_coordinator->isBusy());
                schedulePageSizeRefresh();
            });

    if (m_registry != nullptr) {
        connect(m_registry, &SourceRegistry::changed, this,
                &SearchPanelController::refreshSourceNames);
    }
    refreshSourceNames();
    applyButtonIcons(false);

    connect(m_ui.searchButton, &QPushButton::clicked,
            this, &SearchPanelController::toggleSearch);
    connect(m_ui.edit, &QLineEdit::returnPressed,
            this, &SearchPanelController::toggleSearch);

    connect(m_ui.prevButton, &QPushButton::clicked, this, [this] {
        if (m_page <= 0)
            return;
        --m_page;
        applyPage();
    });
    connect(m_ui.nextButton, &QPushButton::clicked, this, [this] {
        if (m_page + 1 >= pageCount())
            return;
        ++m_page;
        applyPage();
    });

    connect(m_ui.list, &QWidget::customContextMenuRequested,
            this, &SearchPanelController::handleContextMenu);
    connect(m_ui.list, &QAbstractItemView::doubleClicked,
            this, &SearchPanelController::handleActivated);

    connect(m_coordinator, &SearchCoordinator::searchStarted, this, [this] {
        m_suggestionsSuppressed = true;
        hideSuggestions();
        // 新一轮搜索从第一页开始；本轮后续的增量/最终结果不能再把用户
        // 已翻到的页强行拉回第一页。
        m_page = 0;
        m_searchDiagnostic.clear();
        m_ui.searchButton->setEnabled(true);
        applyButtonIcons(true);
        if (m_lastIntent == SearchIntent::Latest)
            emit statusMessage(tr("正在发现最新内容…"));
        else if (m_lastIntent == SearchIntent::Random)
            emit statusMessage(tr("正在随机推荐…"));
        else
            emit statusMessage(tr("搜索中…"));
        // 一发起搜索就把折叠着的搜索列表放出来
        setAreaVisible(true);
    });
    connect(m_coordinator, &SearchCoordinator::searchPartial, this,
            [this](const QVector<MediaItem> &items, int filtered, int done, int total) {
                m_results = items;
                setAreaVisible(true);
                applyFilters(false);
                schedulePageSizeRefresh();
                emit statusMessage(
                    tr("搜索中… 已完成 %1/%2 个源，当前 %3 条%4")
                        .arg(done)
                        .arg(total)
                        .arg(items.size())
                        .arg(filtered > 0 ? tr("（已过滤 %1 条）").arg(filtered) : QString()));
            });
    connect(m_coordinator, &SearchCoordinator::searchDiagnostics, this,
            [this](int hitSources, int emptySources, int failedSources, int totalSources,
                   qint64 elapsedMs) {
                // 单源搜索的“1/1 个源有结果”没有信息量；只有多源或确有失败时才展示。
                if (totalSources <= 1 && failedSources == 0) {
                    m_searchDiagnostic.clear();
                    return;
                }
                QStringList parts;
                parts.append(tr("%1/%2 个源有结果").arg(hitSources).arg(totalSources));
                if (emptySources > 0)
                    parts.append(tr("%1 个源无结果").arg(emptySources));
                if (failedSources > 0)
                    parts.append(tr("%1 个源失败").arg(failedSources));
                parts.append(tr("耗时 %1 秒")
                                 .arg(QString::number(elapsedMs / 1000.0, 'f', 1)));
                m_searchDiagnostic = parts.join(QStringLiteral("，"));
            });
    connect(m_coordinator, &SearchCoordinator::searchSucceeded, this,
            [this](const QVector<MediaItem> &items, int filtered, const QStringList &failed) {
                showResults(items);

                // showResults 已按 URL 去重，状态栏统计必须用去重后的 m_results；
                // 否则“共 N 条”会比列表实际条数多。
                int playlistCount = 0;
                int musicCount = 0;
                int videoEpisodes = 0;
                for (const MediaItem &item : std::as_const(m_results)) {
                    if (item.isPlaylist())
                        ++playlistCount;
                    else if (item.type == MediaType::Video)
                        ++videoEpisodes;
                    else
                        ++musicCount;
                }
                const int videoEntries = countVideoEntries(m_results);

                QString text;
                if (m_results.isEmpty()) {
                    if (filtered > 0) {
                        // 有结果但被筛掉了，和源真没命中是两种情况；直接告诉用户
                        // 下一步可以清除筛选，而不是让“未搜索到结果”看起来像没网。
                        text = tr("未搜索到可播放结果（已过滤 %1 条）；可清除结果筛选查看")
                                   .arg(filtered);
                    } else if (m_lastIntent == SearchIntent::Latest) {
                        text = tr("未找到最新内容；可确认影视源已启用并检查源站入口");
                    } else if (m_lastIntent == SearchIntent::Random) {
                        text = tr("未找到随机推荐内容；可确认影视源已启用并稍后重试");
                    } else if (failed.isEmpty()) {
                        text = tr("未搜索到结果；可缩短关键词，或切换音乐/影视范围再试");
                    } else {
                        text = tr("未搜索到结果；可稍后重试或关闭失败源");
                    }
                } else if (m_lastIntent != SearchIntent::Normal) {
                    QStringList parts;
                    if (playlistCount > 0)
                        parts.append(tr("歌单 %1 个").arg(playlistCount));
                    if (videoEntries > 0)
                        parts.append(tr("影视 %1 部").arg(videoEntries));
                    if (musicCount > 0)
                        parts.append(tr("音乐 %1 首").arg(musicCount));
                    if (parts.isEmpty())
                        parts.append(tr("结果 %1 条").arg(m_results.size()));
                    text = tr("搜索完成：%1，共 %2 页")
                               .arg(parts.join(QStringLiteral("，")))
                               .arg(pageCount());
                    if (videoEpisodes > videoEntries)
                        text += tr("（影视共 %1 集）").arg(videoEpisodes);
                    if (filtered > 0)
                        text += tr("（已过滤 %1 条）").arg(filtered);
                } else {
                    text = tr("搜索完成：音乐 %1 首，视频 %2 个，共 %3 页")
                               .arg(musicCount)
                               .arg(videoEntries)
                               .arg(pageCount());
                    if (videoEpisodes > videoEntries)
                        text += tr("（影视共 %1 集）").arg(videoEpisodes);
                    if (filtered > 0)
                        text += tr("（已过滤 %1 条）").arg(filtered);
                }
                if (!m_searchDiagnostic.isEmpty())
                    text += tr("；%1").arg(m_searchDiagnostic);
                if (!failed.isEmpty()) {
                    // 状态栏只放前两条，且单条过长时截断，避免把整串技术失败原因铺满
                    QStringList shown;
                    for (int i = 0; i < failed.size() && i < 2; ++i) {
                        QString detail = failed.at(i);
                        if (detail.size() > 90)
                            detail = detail.left(90) + QStringLiteral("…");
                        shown.append(detail);
                    }
                    text += tr("；失败：%1").arg(shown.join(QStringLiteral("、")));
                    if (failed.size() > shown.size())
                        text += tr(" 等 %1 个源").arg(failed.size());
                }
                emit statusMessage(text);
            });
    connect(m_coordinator, &SearchCoordinator::searchFinished, this, [this] {
        m_ui.searchButton->setEnabled(true);
        applyButtonIcons(false);
    });
}

/// @brief 创建类型/来源/品质筛选栏，并接上联想词列表。
/// @note 筛选栏挂在宿主容器的现有布局上，不写死布局类型和插入位置，
///       避免布局调整后筛选栏丢失或跑到窗口底部；联想列表用普通子控件而非
///       QCompleter 顶层 popup，防止独立窗口里 popup 抢焦点吞点击。
void SearchPanelController::setupDiscoveryFeatures()
{
    // 搜索框后的范围选择：决定请求下发给哪些源；与结果列表的类型筛选是两回事。
    if (m_ui.scopeCombo != nullptr) {
        m_ui.scopeCombo->clear();
        m_ui.scopeCombo->addItem(tr("全部"), int(SearchScope::All));
        m_ui.scopeCombo->addItem(tr("音乐"), int(SearchScope::Music));
        m_ui.scopeCombo->addItem(tr("影视"), int(SearchScope::Video));
        m_ui.scopeCombo->setItemData(0, tr("搜索全部启用的音乐源和影视源"), Qt::ToolTipRole);
        m_ui.scopeCombo->setItemData(1, tr("只搜索已启用的音乐源"), Qt::ToolTipRole);
        m_ui.scopeCombo->setItemData(2, tr("只搜索已启用的影视源"), Qt::ToolTipRole);
        m_ui.scopeCombo->setCurrentIndex(0);
        // 主题 QSS 给 QComboBox 的 min-height 只有 26px，会把 44px 的搜索行压矮；
        // 这里固定 100×44，和搜索框、搜索按钮同高，避免视觉上参差不齐。
        m_ui.scopeCombo->setFixedSize(100, 44);
    }

    // 类型/来源/品质筛选：固定放在搜索框正下方的宿主容器里。
    // 不再按根布局索引插入，避免标题/品牌行增删后跑到窗口底部。
    QWidget *filterHost = m_ui.filterHost;
    if (filterHost == nullptr)
        filterHost = m_ui.sidebar;
    if (filterHost != nullptr) {
        // 宿主容器的布局可能是 QVBoxLayout，也可能是 QGridLayout/QHBoxLayout，
        // 因此只按 QLayout 基类能力处理，不写死具体布局类型。
        if (auto *layout = filterHost->layout(); layout != nullptr) {
            auto *filterBar = new QWidget(filterHost);
            filterBar->setObjectName(QStringLiteral("searchFilterBar"));
            auto *filterLayout = new QGridLayout(filterBar);
            filterLayout->setContentsMargins(0, 2, 0, 2);
            // 五个筛选项排成一行：减少纵向占用，避免侧栏较矮时把结果列表挤掉。
            // 列间距从 6 收到 4，给窄侧栏多留一点文字宽度。
            filterLayout->setHorizontalSpacing(4);
            filterLayout->setVerticalSpacing(0);

            auto makeCombo = [filterBar](const QString &name) {
                auto *combo = new QComboBox(filterBar);
                combo->setObjectName(name);
                combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
                combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
                combo->setMinimumContentsLength(3);
                return combo;
            };
            m_typeFilter = makeCombo(QStringLiteral("combo_searchType"));
            m_typeFilter->addItem(tr("类型:全部"), -1);
            m_typeFilter->addItem(tr("音乐"), int(MediaType::Music));
            m_typeFilter->addItem(tr("影视"), int(MediaType::Video));

            m_sourceFilter = makeCombo(QStringLiteral("combo_searchSource"));
            m_qualityFilter = makeCombo(QStringLiteral("combo_searchQuality"));
            m_qualityFilter->addItem(tr("品质:全部"), QString());
            for (const QString &quality : {QStringLiteral("4K"), QStringLiteral("1080P"),
                                           QStringLiteral("720P"), QStringLiteral("HDR"),
                                           QStringLiteral("无损"), QStringLiteral("HQ"),
                                           QStringLiteral("高清")}) {
                m_qualityFilter->addItem(quality, quality);
            }

            // 音乐搜索里试听片段和电台常与完整歌曲混在一起；给用户一个只留
            // 完整内容的出口，同时保留试听/电台单独查看的能力。
            m_contentFilter = makeCombo(QStringLiteral("combo_searchContent"));
            m_contentFilter->addItem(tr("内容:全部"), QString());
            m_contentFilter->addItem(tr("完整内容"), QStringLiteral("complete"));
            m_contentFilter->addItem(tr("试听"), QStringLiteral("preview"));
            m_contentFilter->addItem(tr("电台"), QStringLiteral("radio"));
            m_contentFilter->addItem(tr("歌单"), QStringLiteral("playlist"));
            m_contentFilter->setItemData(
                1, tr("排除试听片段和电台，只保留完整歌曲或影视正片"), Qt::ToolTipRole);
            m_contentFilter->setItemData(2, tr("只显示试听片段"), Qt::ToolTipRole);
            m_contentFilter->setItemData(3, tr("只显示电台节目"), Qt::ToolTipRole);
            m_contentFilter->setItemData(4, tr("只显示可展开的歌单"), Qt::ToolTipRole);

            // 影视搜索经常把同一部剧的多集拆成多条；合集/单条筛选让用户
            // 可以只看能整组加入列表的合集，或只看零散单条。
            m_collectionFilter = makeCombo(QStringLiteral("combo_searchCollection"));
            m_collectionFilter->addItem(tr("结果:全部"), QString());
            m_collectionFilter->addItem(tr("合集"), QStringLiteral("collection"));
            m_collectionFilter->addItem(tr("单条"), QStringLiteral("single"));
            m_collectionFilter->setItemData(1, tr("只显示多集合集，单集仍保留在合集内"),
                                            Qt::ToolTipRole);
            m_collectionFilter->setItemData(2, tr("只显示不属于多集合集的单条结果"),
                                            Qt::ToolTipRole);

            filterLayout->addWidget(m_typeFilter, 0, 0);
            filterLayout->addWidget(m_qualityFilter, 0, 1);
            filterLayout->addWidget(m_sourceFilter, 0, 2);
            filterLayout->addWidget(m_contentFilter, 0, 3);
            filterLayout->addWidget(m_collectionFilter, 0, 4);
            for (int column = 0; column < 5; ++column)
                filterLayout->setColumnStretch(column, 1);
            if (m_ui.filterHost != nullptr) {
                layout->addWidget(filterBar);
            } else if (auto *box = qobject_cast<QBoxLayout *>(layout)) {
                // 只有线性布局能按索引插入；QLayout 基类没有 insertWidget。
                box->insertWidget(qMin(3, box->count()), filterBar);
            } else {
                layout->addWidget(filterBar);
            }

            connect(m_typeFilter, &QComboBox::currentIndexChanged, this,
                    [this] { applyFilters(); });
            connect(m_sourceFilter, &QComboBox::currentIndexChanged, this,
                    [this] { applyFilters(); });
            connect(m_qualityFilter, &QComboBox::currentIndexChanged, this,
                    [this] { applyFilters(); });
            connect(m_contentFilter, &QComboBox::currentIndexChanged, this,
                    [this] { applyFilters(); });
            connect(m_collectionFilter, &QComboBox::currentIndexChanged, this,
                    [this] { applyFilters(); });
        }
    }

    // 历史 + 热门 + 当前结果标题组成联想词库。联想列表是搜索窗内的普通子控件，
    // 不使用 QCompleter 的顶层 popup：独立对话框里 popup 会变成最上层窗口，
    // 抢走焦点和鼠标并吞掉点击，用户看到的就是整个搜索窗无响应。
    m_suggestionTimer = new QTimer(this);
    m_suggestionTimer->setSingleShot(true);
    m_suggestionTimer->setInterval(150);
    connect(m_suggestionTimer, &QTimer::timeout, this,
            [this] { updateSuggestions(false); });
    connect(m_ui.edit, &QLineEdit::textChanged, this, [this] {
        // 用户实际改字时恢复联想；toggleSearch 之后程序不再改文本，
        // 所以结果返回时不会被 rebuildSuggestions() 重新弹出来。
        m_suggestionsSuppressed = false;
        // 连续输入时不要每次按键都清空/重填联想列表；停顿 150ms 再刷新，
        // 输入框被清空则立即收起，避免旧候选残留。
        if (m_ui.edit->text().trimmed().isEmpty()) {
            m_suggestionTimer->stop();
            hideSuggestions();
        } else {
            m_suggestionTimer->start();
        }
    });
    if (m_ui.suggestList != nullptr) {
        connect(m_ui.suggestList, &QListWidget::itemClicked, this,
                [this](QListWidgetItem *item) { applySuggestion(item); });
    }
    if (m_ui.sidebar != nullptr)
        m_ui.sidebar->installEventFilter(this);

    rebuildSuggestions();
    // setupUi 阶段筛选下拉还没创建，源名在这里补一次，避免“来源”框空白。
    refreshSourceNames();
}

/// @brief 用“搜索历史 + 内置热词 + 当前结果标题”重建联想词库（最多 40 条）。
void SearchPanelController::rebuildSuggestions()
{
    QStringList words = AppSettings::searchHistory();
    static const QStringList hot = {
        QStringLiteral("周杰伦"), QStringLiteral("经典老歌"), QStringLiteral("华语流行"),
        QStringLiteral("Taylor Swift"), QStringLiteral("演唱会"),
        QStringLiteral("复仇者联盟"), QStringLiteral("流浪地球"), QStringLiteral("4K 电影"),
        QStringLiteral("纪录片"), QStringLiteral("无损音乐")};
    for (const QString &word : hot) {
        if (!words.contains(word))
            words.append(word);
    }
    // 当前结果标题也参与联想：搜过一次后，输入演员/片名片段能直接命中。
    for (const MediaItem &item : std::as_const(m_results)) {
        const QString title = item.title.trimmed();
        if (!title.isEmpty() && title.size() <= 24 && !words.contains(title))
            words.append(title);
        if (words.size() >= 40)
            break;
    }
    m_suggestions = words;
    // 打开窗口时是程序聚焦，不弹历史/热门；用户用鼠标点进输入框时才展开。
    updateSuggestions(false);
}

/// @brief 按当前输入前缀过滤联想词并显示，最多 8 条。
/// @param showAll true 时即使输入为空也展示全部词（用于点击输入框展开历史）。
void SearchPanelController::updateSuggestions(bool showAll)
{
    if (m_ui.suggestList == nullptr || m_ui.edit == nullptr)
        return;

    // 搜索已发起/结果已返回：联想层保持关闭，不能挡住结果列表。
    if (m_suggestionsSuppressed) {
        hideSuggestions();
        return;
    }

    const QString prefix = m_ui.edit->text().trimmed();
    if (prefix.isEmpty() && !showAll) {
        hideSuggestions();
        return;
    }

    QStringList matches;
    for (const QString &word : std::as_const(m_suggestions)) {
        if (prefix.isEmpty() || word.contains(prefix, Qt::CaseInsensitive))
            matches.append(word);
        if (matches.size() >= 8)
            break;
    }

    if (matches.isEmpty()) {
        hideSuggestions();
        return;
    }

    m_ui.suggestList->clear();
    for (const QString &word : std::as_const(matches))
        m_ui.suggestList->addItem(word);
    updateSuggestionGeometry();
    m_ui.suggestList->show();
    m_ui.suggestList->raise();
}

/// @brief 把联想列表贴在搜索框下方，并按行数/可用高度限制其高度。
void SearchPanelController::updateSuggestionGeometry()
{
    if (m_ui.suggestList == nullptr || m_ui.edit == nullptr || m_ui.sidebar == nullptr)
        return;

    const QPoint topLeft =
        m_ui.edit->mapTo(m_ui.sidebar, QPoint(0, m_ui.edit->height() + 4));
    int rowHeight = m_ui.suggestList->sizeHintForRow(0);
    if (rowHeight <= 0)
        rowHeight = 34;
    int height = m_ui.suggestList->count() * rowHeight + 12;
    height = qMin(height, 8 * rowHeight + 12);
    height = qMin(height, m_ui.sidebar->height() - topLeft.y() - 8);
    // 搜索框贴近窗口底部时可用高度可能为负；负高度会让列表反向绘制/闪一下。
    height = qMax(0, height);
    if (height <= 0) {
        hideSuggestions();
        return;
    }
    m_ui.suggestList->setGeometry(topLeft.x(), topLeft.y(), m_ui.edit->width(), height);
}

/// @brief 隐藏联想列表。
void SearchPanelController::hideSuggestions()
{
    if (m_ui.suggestList != nullptr)
        m_ui.suggestList->hide();
}

/// @brief 点击联想词：填词并立即发起搜索。
/// @param item 被点击的联想词项。
void SearchPanelController::applySuggestion(QListWidgetItem *item)
{
    if (item == nullptr || m_ui.edit == nullptr)
        return;
    const QString text = item->text();
    hideSuggestions();
    {
        // 填词过程不要再触发一次联想刷新，否则列表会在搜索前闪回来。
        QSignalBlocker blocker(m_ui.edit);
        m_ui.edit->setText(text);
        m_ui.edit->setCursorPosition(text.size());
    }
    toggleSearch();
}

/// @brief 把关键词放到搜索历史最前并重建联想。
/// @param keyword 用户实际搜索的关键词。
void SearchPanelController::rememberKeyword(const QString &keyword)
{
    QStringList history = AppSettings::searchHistory();
    history.removeAll(keyword);
    history.prepend(keyword);
    AppSettings::setSearchHistory(history);
    rebuildSuggestions();
}

/// @brief 按类型/来源/品质过滤结果并重排分页。
/// @param resetPage true 时回到第一页（筛选条件变化时用）。
void SearchPanelController::applyFilters(bool resetPage)
{
    if (m_typeFilter == nullptr || m_sourceFilter == nullptr || m_qualityFilter == nullptr) {
        m_filteredResults = m_results;
        m_visibleResults = collapseSearchCollections(m_filteredResults);
        if (resetPage)
            m_page = 0;
        applyPage();
        return;
    }

    const int typeValue = m_typeFilter->currentData().toInt();
    const QString sourceId = m_sourceFilter->currentData().toString();
    const QString quality = m_qualityFilter->currentData().toString();
    const QString content =
        m_contentFilter != nullptr ? m_contentFilter->currentData().toString() : QString();
    const QString collection =
        m_collectionFilter != nullptr ? m_collectionFilter->currentData().toString()
                                      : QString();

    // 先做无形态筛选，再统计每个合集键在当前筛选下还剩多少集。
    // 否则用户再按品质筛掉大部分集数后，只剩 1 集的合集会被误判成“单条”。
    QVector<MediaItem> base;
    base.reserve(m_results.size());
    for (const MediaItem &item : std::as_const(m_results)) {
        if (typeValue >= 0 && int(item.type) != typeValue)
            continue;
        if (!sourceId.isEmpty() && item.sourceId != sourceId)
            continue;
        if (!quality.isEmpty()
            && !item.quality.contains(quality, Qt::CaseInsensitive))
            continue;
        if (content == QLatin1String("complete")) {
            // 空 streamScope 表示完整歌曲/影视正片；试听、电台、歌单都必须排除。
            if (!item.streamScope.isEmpty())
                continue;
        } else if (content == QLatin1String("playlist")) {
            if (!item.isPlaylist())
                continue;
        } else if (!content.isEmpty() && item.streamScope != content) {
            continue;
        }
        base.append(item);
    }

    m_filteredResults.clear();
    if (collection.isEmpty()) {
        m_filteredResults = base;
    } else {
        QHash<QString, int> countByKey;
        for (const MediaItem &item : std::as_const(base)) {
            if (!item.collectionKey.isEmpty())
                ++countByKey[item.collectionKey];
        }
        const bool wantCollection = collection == QLatin1String("collection");
        for (const MediaItem &item : std::as_const(base)) {
            const bool isCollection =
                !item.collectionKey.isEmpty() && countByKey.value(item.collectionKey) > 1;
            if (isCollection == wantCollection)
                m_filteredResults.append(item);
        }
    }
    // 分页按折叠后的展示行计算，否则一部 129 集的剧仍会占满十几页；
    // 展开用的原始条目留在 m_filteredResults/m_results 里。
    m_visibleResults = collapseSearchCollections(m_filteredResults);

    if (resetPage)
        m_page = 0;
    applyPage();
}

/// @brief 若输入是 http(s) 地址，按直链或网页解析处理。
/// @param text 搜索框内容。
/// @return true 表示已按链接处理，不再走关键词搜索。
bool SearchPanelController::tryHandlePastedLink(const QString &text)
{
    if (!looksLikeHttpUrl(text))
        return false;

    const QUrl url(text);
    if (isDirectMediaPath(url.path())) {
        handleDirectMediaLink(url);
        return true;
    }
    handleWebPageLink(url);
    return true;
}

/// @brief 把音视频直链直接变成一条可播放结果（扩展名决定音乐/影视）。
/// @param url 直链地址。
void SearchPanelController::handleDirectMediaLink(const QUrl &url)
{
    const QString suffix = url.path().section(QLatin1Char('.'), -1).toLower();
    const bool audio = MediaExtensions::isAudioSuffix(suffix);

    MediaItem item;
    item.type = audio ? MediaType::Music : MediaType::Video;
    item.title = directMediaTitle(url);
    item.url = url;
    item.sourceOrigin = HeaderPolicy::originOnly(url);
    item.online = true;
    item.sourceId = QStringLiteral("link");
    item.quality = inferQuality(item.title + QLatin1Char(' ') + url.toString(), item.type);
    if (item.quality.isEmpty())
        item.quality = tr("标准");

    m_results = {item};
    m_page = 0;
    MVP_LOG_INFO(lcSearchPanel) << "识别到媒体直链" << item.title
                                << HeaderPolicy::originOnly(url);
    setAreaVisible(true);
    applyFilters();
    schedulePageSizeRefresh();
    emit statusMessage(tr("已识别为%1直链：%2（双击播放或右键下载）")
                           .arg(audio ? tr("音乐") : tr("影视"), item.title));
}

/// @brief 拉取网页并从中提取可播放的音视频地址，生成一条结果。
/// @param url 网页地址。
/// @note 用序号 m_linkParseSerial 丢弃过期回调；响应体受 NetLimits::kHtmlBytes 限制。
void SearchPanelController::handleWebPageLink(const QUrl &url)
{
    if (m_http == nullptr) {
        MVP_LOG_WARNING(lcSearchPanel) << "网页链接解析不可用";
        emit statusMessage(tr("网页链接解析不可用"));
        return;
    }
    MVP_LOG_INFO(lcSearchPanel) << "开始解析网页链接" << HeaderPolicy::originOnly(url);
    emit statusMessage(tr("正在解析网页中的音视频地址…"));

    const int serial = ++m_linkParseSerial;
    QPointer<SearchPanelController> self(this);
    m_http->fetch(
        url, QByteArray(), {},
        [self, url, serial](QNetworkReply *reply) {
            if (self.isNull()) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            if (serial != self->m_linkParseSerial) {
                // 已作废的回调仍要释放 reply，否则每次换搜索都会漏一个已完成的响应。
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            if (reply == nullptr) {
                MVP_LOG_WARNING(lcSearchPanel) << "网页打开失败，响应为空"
                                               << HeaderPolicy::originOnly(url);
                emit self->statusMessage(tr("网页打开失败，检查链接是否可访问"));
                return;
            }
            if (!HttpClient::isHttpSuccess(reply)) {
                const QString error = HttpClient::describeError(reply);
                MVP_LOG_WARNING(lcSearchPanel) << "网页打开失败" << error
                                               << HeaderPolicy::originOnly(url);
                reply->deleteLater();
                emit self->statusMessage(tr("网页打开失败：%1").arg(error));
                return;
            }
            bool exceeded = false;
            const QByteArray body = HttpClient::readAllLimited(reply,
                                                               NetLimits::kHtmlBytes,
                                                               &exceeded);
            reply->deleteLater();
            if (exceeded) {
                MVP_LOG_WARNING(lcSearchPanel) << "网页内容超过解析上限"
                                               << HeaderPolicy::originOnly(url);
                emit self->statusMessage(tr("网页内容过大，未继续解析"));
                return;
            }

            const QString html = QString::fromUtf8(body);
            const QUrl mediaUrl = PageMediaExtractor::extractMediaUrl(html, url);
            if (mediaUrl.isEmpty()) {
                MVP_LOG_WARNING(lcSearchPanel) << "网页中没有找到可播放地址"
                                               << HeaderPolicy::originOnly(url);
                emit self->statusMessage(
                    tr("没有在网页里找到可直接播放的地址，可改用直链或搜索关键词"));
                return;
            }

            MediaItem item;
            // 粘贴进来的播放页也可能是音乐站：按解析出的后缀分类型，否则音频
            // 条目会被记成影视，品质栏和音乐/影视分组都会错位。
            item.type = MediaExtensions::isAudioSuffix(
                            MediaExtensions::suffixFromUrl(mediaUrl))
                            ? MediaType::Music
                            : MediaType::Video;
            item.title = pageTitle(html);
            if (item.title.isEmpty())
                item.title = directMediaTitle(mediaUrl);
            item.url = mediaUrl;
            item.webUrl = url;
            item.sourceOrigin = HeaderPolicy::originOnly(url);
            item.online = true;
            item.sourceId = QStringLiteral("link");
            item.headers.insert(QStringLiteral("Referer"),
                                HeaderPolicy::refererHeaderValue(url));
            item.quality = inferQuality(item.title + QLatin1Char(' ')
                                            + mediaUrl.toString(), item.type);
            if (item.quality.isEmpty())
                item.quality = tr("标准");

            self->m_results = {item};
            self->m_page = 0;
            MVP_LOG_INFO(lcSearchPanel) << "网页解析得到播放地址" << item.title
                                        << HeaderPolicy::originOnly(mediaUrl);
            self->setAreaVisible(true);
            self->applyFilters();
            self->schedulePageSizeRefresh();
            emit self->statusMessage(tr("已从网页解析到播放地址：%1，双击播放")
                                         .arg(item.title));
        },
        NetLimits::kHtmlBytes, HeaderPolicy::originOnly(url));
}

/// @brief 按搜索进行中/空闲切换搜索与翻页按钮的图标和提示。
/// @param busy 当前是否有搜索在途。
void SearchPanelController::applyButtonIcons(bool busy)
{
    // 搜索键有渐变底色，图标必须强制白色，不能跟随主题前景色。
    UiIcons::apply(m_ui.searchButton, busy ? QStringLiteral("cancel")
                                                  : QStringLiteral("search"),
                   busy ? tr("取消搜索") : tr("搜索"), 18, QColor(Qt::white));
    UiIcons::apply(m_ui.prevButton, QStringLiteral("page-prev"), tr("上一页"), 18);
    UiIcons::apply(m_ui.nextButton, QStringLiteral("page-next"), tr("下一页"), 18);
}

/// @brief 搜索按钮/回车入口：忙时取消，否则按链接或关键词发起搜索。
void SearchPanelController::toggleSearch()
{
    // 从点击搜索/回车开始，联想层就不再参与，直到用户重新编辑关键词。
    m_suggestionsSuppressed = true;
    if (m_suggestionTimer != nullptr)
        m_suggestionTimer->stop();
    hideSuggestions();
    // 新的搜索/链接操作会作废上一条网页解析回调。
    ++m_linkParseSerial;
    if (m_coordinator->isBusy()) {
        cancelSearch();
        return;
    }

    const QString keyword = m_ui.edit->text().trimmed();
    if (keyword.isEmpty()) {
        MVP_LOG_WARNING(lcSearchPanel) << "搜索关键词为空";
        emit statusMessage(tr("请输入搜索关键词"));
        return;
    }

    // 粘贴的是网页/媒体直链时不再走多源关键词搜索，直接解析成一条可播放结果。
    m_lastIntent = SearchIntent::Normal;
    if (tryHandlePastedLink(keyword))
        return;

    hideSuggestions();
    rememberKeyword(keyword);
    // 只在这里解析一次意图：搜索按钮/回车、范围选择和状态栏统计共用同一结论。
    const SearchQuery query = SearchQuery::parse(keyword);
    m_lastIntent = query.intent;
    if (m_playlistResolver != nullptr)
        m_playlistResolver->abort();
    m_resolvingPlaylists.clear();
    const SearchScope scope =
        m_ui.scopeCombo != nullptr
            ? static_cast<SearchScope>(m_ui.scopeCombo->currentData().toInt())
            : SearchScope::All;
    MVP_LOG_INFO(lcSearchPanel) << "发起关键词搜索" << keyword
                                << static_cast<int>(scope)
                                << "意图" << static_cast<int>(query.intent)
                                << AppSettings::searchLimit();
    m_coordinator->search(keyword, AppSettings::searchLimit(), scope);
}

/// @brief 取消进行中的聚合搜索。
void SearchPanelController::cancelSearch()
{
    if (!m_coordinator->isBusy())
        return;
    MVP_LOG_INFO(lcSearchPanel) << "取消搜索";
    m_coordinator->cancel();
    emit statusMessage(tr("搜索已取消"));
}

/// @brief 用源注册表刷新“来源”筛选下拉和结果委托里的源名显示。
/// @note 当前选中的源被删除时退回“全部”，并重新过滤一次列表。
void SearchPanelController::refreshSourceNames()
{
    QHash<QString, QString> names;
    if (m_registry != nullptr) {
        for (const SourceConfig &config : m_registry->sources())
            names.insert(config.id, config.name);
    }
    names.insert(QStringLiteral("link"), tr("直链/网页"));
    if (m_delegate != nullptr)
        static_cast<SearchItemDelegate *>(m_delegate)->setSourceNames(names);

    if (m_sourceFilter == nullptr)
        return;
    const QString previous = m_sourceFilter->currentData().toString();
    QSignalBlocker blocker(m_sourceFilter);
    m_sourceFilter->clear();
    m_sourceFilter->addItem(tr("来源:全部"), QString());
    if (m_registry != nullptr) {
        for (const SourceConfig &config : m_registry->sources())
            m_sourceFilter->addItem(config.name, config.id);
    }
    m_sourceFilter->addItem(tr("直链/网页"), QStringLiteral("link"));
    const int restored = m_sourceFilter->findData(previous);
    m_sourceFilter->setCurrentIndex(restored >= 0 ? restored : 0);
    // 当前筛选的源被删除后，下拉会退回“全部”；此时必须重新过滤，
    // 否则列表仍停在只显示已删除源结果的状态。
    if (!previous.isEmpty() && restored < 0)
        applyFilters(false);
}

/// @brief 折叠或展开整个搜索结果区（标题、列表、分页）。
/// @param visible true 展开并重算每页条数。
void SearchPanelController::setAreaVisible(bool visible)
{
    m_ui.titleLabel->setVisible(visible);
    m_ui.list->setVisible(visible);
    m_ui.pager->setVisible(visible);
    if (visible)
        schedulePageSizeRefresh();
}

/// @brief 统一处理搜索框、侧栏和结果视口的事件：联想展开/收起、尺寸变化重算分页。
bool SearchPanelController::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_ui.sidebar
        && (event->type() == QEvent::Resize || event->type() == QEvent::Show)
        && m_ui.suggestList != nullptr && m_ui.suggestList->isVisible()) {
        updateSuggestionGeometry();
    }

    if (watched == m_ui.edit) {
        if (event->type() == QEvent::FocusIn) {
            // 只有鼠标点进输入框才展开历史/热门；打开窗口时的程序聚焦不弹列表。
            if (static_cast<QFocusEvent *>(event)->reason() == Qt::MouseFocusReason) {
                m_suggestionsSuppressed = false;
                updateSuggestions(true);
            }
        } else if (event->type() == QEvent::MouseButtonPress
                   && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton) {
            // 输入框已经持有焦点时再点一次不会再发 FocusIn，这里补一次展开。
            m_suggestionsSuppressed = false;
            updateSuggestions(true);
        } else if (event->type() == QEvent::FocusOut
                   || (event->type() == QEvent::KeyPress
                       && static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape)) {
            // 失焦与 Esc 都只是收起建议列表，合并处理避免重复分支。
            hideSuggestions();
        }
    }
    if (watched == m_ui.pageEdit) {
        if (event->type() == QEvent::MouseButtonPress
            && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton
            && m_ui.pageEdit->isReadOnly()) {
            beginPageJump();
            return true;
        }
        if (event->type() == QEvent::KeyPress) {
            const int key = static_cast<QKeyEvent *>(event)->key();
            if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                commitPageJump();
                return true;
            }
            if (key == Qt::Key_Escape) {
                cancelPageJump();
                return true;
            }
        } else if (event->type() == QEvent::FocusOut) {
            cancelPageJump();
        }
    }
    if (watched == m_ui.list->viewport()
        && (event->type() == QEvent::Resize || event->type() == QEvent::Show
            || event->type() == QEvent::FontChange)) {
        schedulePageSizeRefresh();
    }
    return QObject::eventFilter(watched, event);
}

/// @brief 把连续的尺寸变化合并到下一拍，只重算一次每页条数。
void SearchPanelController::schedulePageSizeRefresh()
{
    // 视图显示/窗口拖动会连续触发 resize，合并到下一拍只算一次。
    const int serial = ++m_pageSizeSerial;
    QTimer::singleShot(0, this, [this, serial] {
        if (serial != m_pageSizeSerial)
            return;
        refreshPageSize();
    });
}

/// @brief 按结果视口高度和行高重算每页条数，并保持当前首条所在页。
void SearchPanelController::refreshPageSize()
{
    if (m_results.isEmpty() || !m_ui.list->isVisible())
        return;

    int rowHeight = m_ui.list->sizeHintForRow(0);
    if (rowHeight <= 0) {
        // 当前页模型为空时 sizeHintForRow 返回 -1，用字体行高加内边距兜底。
        rowHeight = qMax(30, m_ui.list->fontMetrics().height() + 12);
    }
    // 第一行通常带分组标题，比普通行多一行文字。用第二行估每页条数，
    // 否则页首组头会把每页容量算小一格，窗口稍矮就只剩几行。
    if (m_model->rowCount() > 1
        && !m_model->index(0, 0).data(PlaylistModel::GroupRole).toString().isEmpty()) {
        const int normalHeight = m_ui.list->sizeHintForRow(1);
        if (normalHeight > 0)
            rowHeight = normalHeight;
    }
    const int nextSize = ListMetrics::pageSizeForViewport(
        m_ui.list->viewport()->height(), rowHeight, m_ui.list->spacing());
    if (nextSize == m_pageSize)
        return;

    // 保持当前页第一条不跳走：窗口变高/变矮后重新算它落在第几页。
    const int firstIndex = m_page * m_pageSize;
    m_pageSize = nextSize;
    m_page = firstIndex / m_pageSize;
    applyPage();
}

/// @brief 计算过滤后结果的总页数。
/// @return 页数，无结果时为 0。
int SearchPanelController::pageCount() const
{
    if (m_visibleResults.isEmpty() || m_pageSize <= 0)
        return 0;
    return (m_visibleResults.size() + m_pageSize - 1) / m_pageSize;
}

/// @brief 接收一次搜索的原始结果：去重、展开结果区、刷新联想并保持当前页。
/// @param items 各源返回的原始结果，可能含重复条目。
void SearchPanelController::showResults(const QVector<MediaItem> &items)
{
    // 页数、标题和分页切片必须基于去重后的结果；PlaylistModel::setItems()
    // 还会去重，若这里保留原始条数，会出现“共 N 条但列表更少/空页”。
    m_results = dedupeMediaItems(items);
    MVP_LOG_INFO(lcSearchPanel) << "接收搜索结果" << items.size() << "去重后"
                                << m_results.size();
    // 新搜索的页码已在 searchStarted 归零；搜索进行中用户可能已经翻页，
    // 最终结果到达时保持当前页，不要突然跳回第一页。
    setAreaVisible(true);
    rebuildSuggestions();
    // rebuildSuggestions() 更新词库但不再主动弹层；这里再明确收一次，
    // 防止结果返回时鼠标恰好仍停在输入框上把联想层重新显示出来。
    hideSuggestions();
    applyFilters(false);
    schedulePageSizeRefresh();
}

/// @brief 点击页码进入手动输入：临时解除只读并只保留当前页号，避免用户
///        还要自己删掉“/ 总页数”。
void SearchPanelController::beginPageJump()
{
    if (m_ui.pageEdit == nullptr || pageCount() <= 0)
        return;
    m_pageJumpEditing = true;
    m_ui.pageEdit->setReadOnly(false);
    m_ui.pageEdit->setText(QString::number(m_page + 1));
    m_ui.pageEdit->selectAll();
    m_ui.pageEdit->setFocus(Qt::MouseFocusReason);
}

/// @brief 取消输入并恢复“当前 / 总数”的只读显示。
void SearchPanelController::cancelPageJump()
{
    if (m_ui.pageEdit == nullptr || !m_pageJumpEditing)
        return;
    m_pageJumpEditing = false;
    m_ui.pageEdit->setReadOnly(true);
    const int pages = pageCount();
    m_ui.pageEdit->setText(pages > 0 ? tr("%1 / %2").arg(m_page + 1).arg(pages)
                                     : tr("0 / 0"));
}

/// @brief 回车提交页码；非法输入不改变当前页，只提示有效范围。
void SearchPanelController::commitPageJump()
{
    if (m_ui.pageEdit == nullptr || !m_pageJumpEditing)
        return;

    const int pages = pageCount();
    const QString raw = m_ui.pageEdit->text().section(QLatin1Char('/'), 0, 0).trimmed();
    bool ok = false;
    const int requested = raw.toInt(&ok);
    m_pageJumpEditing = false;
    m_ui.pageEdit->setReadOnly(true);

    if (!ok || pages <= 0 || requested < 1 || requested > pages) {
        m_ui.pageEdit->setText(pages > 0 ? tr("%1 / %2").arg(m_page + 1).arg(pages)
                                         : tr("0 / 0"));
        if (pages > 0)
            emit statusMessage(tr("页码需在 1 到 %1 之间").arg(pages));
        return;
    }
    m_page = requested - 1;
    applyPage();
}

/// @brief 按当前页号把过滤结果切片送入模型，并更新标题、页号和翻页按钮状态。
void SearchPanelController::applyPage()
{
    const int pages = pageCount();
    // 增量结果会反复重建当前页；先记住选中条目的身份，整页内容变化后
    // 尽量把选中项恢复到同一行，避免用户刚选的条目突然消失。
    QString selectedIdentity;
    const QModelIndex currentIndex = m_ui.list->currentIndex();
    if (currentIndex.isValid()) {
        const MediaItem current = m_model->itemAt(currentIndex.row());
        if (current.isValid())
            selectedIdentity = mediaIdentity(current);
    }
    bool hasCollections = false;
    for (const MediaItem &item : std::as_const(m_visibleResults)) {
        if (item.collectionSize > 1) {
            hasCollections = true;
            break;
        }
    }
    const bool filtered = m_filteredResults.size() != m_results.size();
    if (hasCollections) {
        m_ui.titleLabel->setText(
            filtered ? tr("搜索结果（已筛选 %1 项 / %2 集）")
                           .arg(m_visibleResults.size())
                           .arg(m_filteredResults.size())
                     : tr("搜索结果（共 %1 项 / %2 集）")
                           .arg(m_visibleResults.size())
                           .arg(m_filteredResults.size()));
    } else if (m_visibleResults.size() == m_results.size()) {
        m_ui.titleLabel->setText(tr("搜索结果（共 %1 条）").arg(m_results.size()));
    } else {
        m_ui.titleLabel->setText(
            tr("搜索结果（显示 %1 / 共 %2 条）")
                .arg(m_visibleResults.size())
                .arg(m_results.size()));
    }
    if (m_ui.pageInfoLabel != nullptr)
        m_ui.pageInfoLabel->setText(tr("每页 %1 项").arg(m_pageSize));

    if (pages <= 0) {
        m_page = 0;
        m_model->clear();
        if (m_ui.pageEdit != nullptr && !m_pageJumpEditing)
            m_ui.pageEdit->setText(tr("0 / 0"));
        m_ui.prevButton->setEnabled(false);
        m_ui.nextButton->setEnabled(false);
        return;
    }

    m_page = qBound(0, m_page, pages - 1);
    const int begin = m_page * m_pageSize;
    const int end = qMin(begin + m_pageSize, m_visibleResults.size());

    // 分组计数按当前筛选后的完整结果算，而不是当前页，避免翻页后组头数字变小。
    // 多集剧按“部”计，同时保留集数，用户能看到折叠后还剩多少集。
    int musicTotal = 0;
    int videoEntries = countVideoEntries(m_filteredResults);
    int videoEpisodes = 0;
    for (const MediaItem &item : std::as_const(m_filteredResults)) {
        if (item.type == MediaType::Video)
            ++videoEpisodes;
        else
            ++musicTotal;
    }

    QVector<MediaItem> slice;
    slice.reserve(end - begin);
    int previousType = -1;
    for (int i = begin; i < end; ++i) {
        MediaItem item = m_visibleResults.at(i);
        const int currentType = static_cast<int>(item.type);
        // 组头只写在组边界和当前页第一行：组内每行都写会让列表变成一堵标题墙；
        // 页首重复一次则保证翻到音乐/影视中段时仍知道自己在哪一组。
        if (currentType != previousType) {
            if (item.type == MediaType::Music) {
                item.searchSectionLabel = tr("音乐（%1 首）").arg(musicTotal);
            } else if (videoEpisodes > videoEntries) {
                item.searchSectionLabel =
                    tr("影视（%1 部 / %2 集）").arg(videoEntries).arg(videoEpisodes);
            } else {
                item.searchSectionLabel = tr("影视（%1 个）").arg(videoEntries);
            }
            previousType = currentType;
        }
        slice.append(item);
    }
    // 常见情况是新源结果排在当前页之后，当前页条目完全没变。
    // 此时不能重置模型：QListView 会丢滚动/选中状态，视觉上像“闪了一下”。
    bool samePageContent = m_model->rowCount() == slice.size();
    if (samePageContent) {
        for (int i = 0; i < slice.size(); ++i) {
            const MediaItem existing = m_model->itemAt(i);
            const MediaItem incoming = slice.at(i);
            if (mediaIdentity(existing) != mediaIdentity(incoming)
                || existing.title != incoming.title
                || existing.quality != incoming.quality
                || existing.searchSectionLabel != incoming.searchSectionLabel) {
                samePageContent = false;
                break;
            }
        }
    }
    if (!samePageContent) {
        m_model->setItems(slice);
        if (!selectedIdentity.isEmpty()) {
            for (int i = 0; i < slice.size(); ++i) {
                if (mediaIdentity(slice.at(i)) == selectedIdentity) {
                    m_ui.list->setCurrentIndex(m_model->index(i, 0));
                    break;
                }
            }
        }
    }

    if (m_ui.pageEdit != nullptr && !m_pageJumpEditing)
        m_ui.pageEdit->setText(tr("%1 / %2").arg(m_page + 1).arg(pages));
    m_ui.prevButton->setEnabled(m_page > 0);
    m_ui.nextButton->setEnabled(m_page + 1 < pages);
}

/// @brief 折叠行背后的全部条目。使用未筛选的 m_results，保证即使当前筛选
///        隐藏了部分集数，加入播放列表时仍是完整一部。
QVector<MediaItem> SearchPanelController::itemsForSearchEntry(const MediaItem &entry) const
{
    if (entry.collectionKey.isEmpty())
        return {entry};

    QVector<MediaItem> items;
    for (const MediaItem &candidate : m_results) {
        if (candidate.collectionKey == entry.collectionKey)
            items.append(candidate);
    }
    if (items.isEmpty())
        items.append(entry);
    return items;
}

/// @brief 结果列表右键菜单：播放、按类型添加到播放列表、下载单条或整组。
/// @param pos 视口内点击位置。
void SearchPanelController::handleContextMenu(const QPoint &pos)
{
    const QModelIndex index = m_ui.list->indexAt(pos);
    if (!index.isValid())
        return;

    const MediaItem item = m_model->itemAt(index.row());
    if (!item.isValid())
        return;

    // 歌单不是媒体直链：右键只给整单加入/临时试听，不给“播放/下载”。
    if (item.isPlaylist()) {
        QMenu playlistMenu(m_ui.list);
        QAction *addAction = playlistMenu.addAction(
            tr("加入播放列表（%1 首）").arg(item.playlistTrackCount));
        QAction *previewAction = playlistMenu.addAction(
            tr("临时播放（%1 首，不保存）").arg(item.playlistTrackCount));
        QAction *openAction = playlistMenu.addAction(tr("在浏览器打开歌单"));
        QAction *chosen = playlistMenu.exec(m_ui.list->viewport()->mapToGlobal(pos));
        if (chosen == addAction)
            requestPlaylistTracks(item);
        else if (chosen == previewAction)
            requestPlaylistTracks(item, true);
        else if (chosen == openAction && !item.webUrl.isEmpty())
            QDesktopServices::openUrl(item.webUrl);
        return;
    }

    const QVector<MediaItem> entries = itemsForSearchEntry(item);
    const bool collection = item.collectionSize > 1;
    QMenu menu(m_ui.list);
    // 集合行不再提供“播放第 1 集”：整部剧/整张专辑的右键入口只保留
    // 添加到播放列表和整组下载，避免用户误以为只处理第一集。
    QAction *playAction = collection ? nullptr : menu.addAction(tr("播放"));
    QAction *addAction = menu.addAction(tr("添加到播放列表"));
    QAction *downloadAction =
        menu.addAction(collection ? tr("下载全集到本地") : tr("下载"));

    QAction *chosen = menu.exec(m_ui.list->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    // menu.exec 期间可能刚好收到新搜索结果并重建模型；此时缓存的条目
    // 已不在当前结果中，继续播放/加入会把上一条搜索的内容误交给播放列表。
    bool stillPresent = false;
    for (const MediaItem &candidate : std::as_const(m_results)) {
        if (mediaIdentity(candidate) == mediaIdentity(item)) {
            stillPresent = true;
            break;
        }
    }
    if (!stillPresent) {
        emit statusMessage(tr("搜索结果已刷新，请重新选择条目"));
        return;
    }

    if (playAction != nullptr && chosen == playAction) {
        // 折叠行只是展示用的“整部剧”条目，真正能播的是背后的第 1 集；
        // 直接把展示条目送进播放列表会把它当成一部单片，标题和地址都不对。
        const MediaItem playable = entries.isEmpty() ? item : entries.first();
        emit mediaActivated(playable);
    } else if (chosen == addAction) {
        // 目标列表由条目类型决定，不再让用户手动区分音乐/视频。
        emit addToPlaylistRequested(entries, item.type);
    } else if (chosen == downloadAction) {
        if (collection)
            emit downloadCollectionRequested(entries);
        else
            emit downloadRequested(entries.isEmpty() ? item : entries.first());
    }
}

/// @brief 双击/回车激活结果项：单条播放，合集整组加入播放列表。
/// @param index 被激活的模型索引。
/// @note 合集行在右键菜单里只提供“添加到播放列表 / 下载全集”，不再提供
///       “播放第 1 集”；双击若仍只播第一集，会和右键语义冲突。
void SearchPanelController::handleActivated(const QModelIndex &index)
{
    if (!index.isValid())
        return;
    const MediaItem item = m_model->itemAt(index.row());
    if (!item.isValid())
        return;

    // 双击歌单行不是播放歌单网页，而是异步解析曲目后整单加入音乐列表。
    if (item.isPlaylist()) {
        requestPlaylistTracks(item);
        return;
    }

    const QVector<MediaItem> entries = itemsForSearchEntry(item);
    if (entries.isEmpty())
        return;

    if (item.collectionSize > 1) {
        // 多集/多首合集：双击等同于右键“添加到播放列表”，一次加入整组。
        emit addToPlaylistRequested(entries, item.type);
        return;
    }
    emit mediaActivated(entries.first());
}

/// @brief 双击/右键“加入播放列表”或“临时播放”后解析歌单曲目。
/// 只接受带 playlistDiscovery 的源；解析期间状态栏提示，完成后按入口
/// 语义发批量加入或临时试听信号。
void SearchPanelController::requestPlaylistTracks(const MediaItem &item, bool previewOnly)
{
    if (item.playlistId.isEmpty()) {
        emit statusMessage(tr("歌单信息不完整"));
        return;
    }
    if (m_resolvingPlaylists.contains(item.playlistId)) {
        emit statusMessage(tr("正在读取该歌单，请稍候…"));
        return;
    }
    const SourceConfig source =
        m_registry != nullptr ? m_registry->sourceById(item.sourceId) : SourceConfig();
    if (!source.isValid() || !source.playlistDiscovery) {
        emit statusMessage(tr("该歌单来源已不可用，请刷新搜索源后再试"));
        return;
    }
    m_resolvingPlaylists.insert(item.playlistId);
    if (previewOnly)
        m_previewPlaylistIds.insert(item.playlistId);
    else
        m_previewPlaylistIds.remove(item.playlistId);
    emit statusMessage(previewOnly ? tr("正在读取歌单，准备临时播放…")
                                  : tr("正在读取歌单曲目…"));
    m_playlistResolver->resolve(source, item.playlistId);
}
