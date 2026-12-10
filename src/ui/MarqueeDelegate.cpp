/// @file MarqueeDelegate.cpp
/// @brief 列表行文字跑马灯委托实现。
#include "ui/MarqueeDelegate.h"
#include "ui/ThemeManager.h"

#include <QApplication>
#include <QAbstractItemView>
#include <QCursor>
#include <QEvent>
#include <QFontMetrics>
#include <QModelIndex>
#include <QMouseEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QVector>

#include <utility>

/// @brief 计算一行文字的可用矩形，必须与 paint 使用同一套 QSS/样式选项。
/// @note 音乐 QListView 与影视 QTreeView 的 item padding 不同；用 visualRect 的
///       宽度粗估时，QSS 实际文本区更窄会得出“放得下”的错误结论，于是 40ms
///       定时器一直不推进。这里统一按 SE_ItemViewItemText 真实矩形判断。
QRect MarqueeDelegate::textRectFor(const QModelIndex &index) const
{
    if (!index.isValid() || m_view == nullptr)
        return QRect();

    const QRect itemRect = m_view->visualRect(index);
    if (!itemRect.isValid())
        return QRect();

    QStyleOptionViewItem opt;
    opt.initFrom(m_view);
    opt.widget = m_view;
    opt.rect = itemRect;
    opt.state |= QStyle::State_Enabled;
    initStyleOption(&opt, index);

    QStyle *style = m_view->style() != nullptr ? m_view->style() : QApplication::style();
    QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, m_view);
    // QStyleSheetStyle 接管 QListView 时经常按“控件宽度”而不是当前 item 的矩形
    // 返回文本区：宽度一旦大于行矩形就不可信，否则会得出“文字放得下”的错误
    // 结论，正在播放的长标题永远停在省略号上（这正是用户反复反馈的“还是没有”）。
    // 不可信时退回“行矩形 + QSS 的左右 padding”。
    if (!textRect.isValid() || textRect.width() >= itemRect.width())
        textRect = itemRect.adjusted(10, 0, -10, 0);

    // 文本区必须落在本行内，再与视口求交：列表被侧栏裁窄后行矩形可能超出视口。
    return textRect.intersected(itemRect).intersected(m_view->viewport()->rect());
}

/// @brief 记录悬停行并只重绘受影响的两行。
void MarqueeDelegate::setHoveredIndex(const QModelIndex &index) const
{
    if (m_hoveredIndex == index)
        return;

    const QPersistentModelIndex previous = m_hoveredIndex;
    m_hoveredIndex = index;
    if (m_view == nullptr)
        return;
    for (const QPersistentModelIndex &candidate : {previous, m_hoveredIndex}) {
        if (!candidate.isValid())
            continue;
        const QRect rect = m_view->visualRect(candidate).intersected(m_view->viewport()->rect());
        if (rect.isValid())
            m_view->viewport()->update(rect);
    }
}

/// @brief 构造委托并启动 40ms 推进定时器。
/// @param view 目标列表视图，必须非空；委托不拥有它。
MarqueeDelegate::MarqueeDelegate(QAbstractItemView *view)
    : QStyledItemDelegate(view)
    , m_view(view)
{
    Q_ASSERT(m_view != nullptr);

    m_timer.setInterval(40);
    // 上下文对象必须是委托本身：委托被 setItemDelegate 替换并析构时，连接
    // 会随 this 一起断开，不能留下“viewport 还活着、lambda 里的 this 已释放”
    // 的悬空回调。
    QObject::connect(&m_timer, &QTimer::timeout, this, [this] { advance(); });
    m_timer.start();

    m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_view->setMouseTracking(true);
    m_view->viewport()->setMouseTracking(true);
    m_view->viewport()->installEventFilter(this);
}

/// @brief 外部同步“正在播放的条目”。
/// @note 只认视图 currentIndex 的版本有个硬伤：用户在播放时点选别的行，
///       currentIndex 立刻跑到被点的行上，正在播放的长标题就不再滚动，
///       看起来就是“跑马灯没了”。这里单独记住播放行，点选不影响它。
void MarqueeDelegate::setPlayingIndex(const QModelIndex &index)
{
    const QPersistentModelIndex previous = m_playingIndex;
    m_playingIndex = index;
    m_phase = 0;

    if (!m_timer.isActive() && m_view != nullptr && m_view->isVisible())
        m_timer.start();
    if (m_view == nullptr)
        return;
    for (const QPersistentModelIndex &candidate : {previous, m_playingIndex}) {
        if (!candidate.isValid())
            continue;
        const QRect rect = m_view->visualRect(candidate);
        if (rect.isValid())
            m_view->viewport()->update(rect.intersected(m_view->viewport()->rect()));
    }
}

/// @brief 列表隐藏时停表、重新可见时重启，避免后台空转。
/// @note 悬停行由 paint 里的 QStyle::State_MouseOver 维护，不再依赖
///       MouseMove 事件；不同平台/浮层窗口下鼠标事件不一定都会送到
///       viewport，按住“事件到达”这一前提正是之前跑马灯时有时无的原因。
///       另外保留 Paint 自愈重启：浮层重挂后个别组合收不到 Show 事件。
bool MarqueeDelegate::eventFilter(QObject *object, QEvent *event)
{
    if (object == m_view->viewport()) {
        if (event->type() == QEvent::Hide || event->type() == QEvent::HideToParent) {
            m_timer.stop();
        } else if (event->type() == QEvent::Show || event->type() == QEvent::ShowToParent
                   || event->type() == QEvent::Paint) {
            if (!m_timer.isActive() && m_view->isVisible())
                m_timer.start();
        } else if (event->type() == QEvent::MouseMove) {
            // 悬停行改为“鼠标事件优先”。只靠 paint 里的 State_MouseOver 时，
            // QSS 主题不同/浮层窗口不追鼠标都会让状态时有时无，表现为
            // “悬停行永远不滚”。这里直接按坐标问视图命中哪一行。
            const QMouseEvent *mouse = static_cast<QMouseEvent *>(event);
            m_hoverFromEvents = true;
            setHoveredIndex(m_view->indexAt(mouse->position().toPoint()));
        } else if (event->type() == QEvent::Leave) {
            m_hoverFromEvents = true;
            setHoveredIndex(QModelIndex());
        }
    }
    return QStyledItemDelegate::eventFilter(object, event);
}

/// @brief 按全局光标位置算出鼠标当前压在哪一行。
/// @note QSS 接管列表后，悬停胶囊由 QStyleSheetStyle 按它自己的 hoverWidget
///       绘制，委托在 paint 里拿到的 option.state 经常没有 State_MouseOver。
///       只认这个状态会让“悬停行”永远进不了跑马灯分支，界面上恒为省略号；
///       光标位置是绘制这一刻的事实，既不受事件投递影响，也不受样式实现影响。
QModelIndex MarqueeDelegate::cursorRow() const
{
    if (m_view == nullptr || m_view->viewport() == nullptr)
        return QModelIndex();
    QWidget *viewport = m_view->viewport();
    if (!viewport->underMouse())
        return QModelIndex();
    const QPoint pos = viewport->mapFromGlobal(QCursor::pos());
    if (!viewport->rect().contains(pos))
        return QModelIndex();
    return m_view->indexAt(pos);
}

/// @brief 该行是否应该滚动。
/// @param hovered 该行此刻是否处于悬停态（样式状态、鼠标事件、光标位置任一成立）。
bool MarqueeDelegate::shouldScroll(const QModelIndex &index, bool hovered) const
{
    if (hovered || index == m_playingIndex)
        return true;
    // 兜底：没有外部同步播放行时（例如测试或其它复用场景）仍按当前行处理。
    return !m_playingIndex.isValid() && index == m_view->currentIndex();
}

/// @brief 文字是否超出该行可用宽度。
bool MarqueeDelegate::overflows(const QModelIndex &index) const
{
    const QString text = index.data(Qt::DisplayRole).toString();
    if (text.isEmpty())
        return false;
    const QRect textRect = textRectFor(index);
    if (textRect.isEmpty())
        return false;
    const QFontMetrics metrics(m_view->font());
    return metrics.horizontalAdvance(text) > textRect.width();
}

/// @brief 绘制列表行；只有播放行或悬停行且文本超宽时才走跑马灯。
/// @note 未滚动时完全交给基类/QSS，保证选中色与主题一致。
void MarqueeDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                            const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);

    const bool mouseOver = (option.state & QStyle::State_MouseOver) != 0;
    // 鼠标事件已经能给出悬停行时，样式状态只做补充，不再反向清空：
    // 两种来源同时写一个成员会互相擦除，悬停行只滚一帧就停。
    if (mouseOver)
        setHoveredIndex(index);
    else if (!m_hoverFromEvents && m_hoveredIndex == index)
        setHoveredIndex(QModelIndex());

    // 悬停判定三路合一：样式状态、鼠标事件、当前光标位置。QSS 下样式状态经常
    // 缺失，只靠它会让悬停行恒为省略号——这正是用户反复报的“还是没有”。
    const QModelIndex cursorIndex = cursorRow();
    const bool hovered = mouseOver || (cursorIndex.isValid() && cursorIndex == index)
                      || (m_hoveredIndex.isValid() && m_hoveredIndex == index);

    const QString text = opt.text;
    const QWidget *widget = opt.widget;
    QStyle *style = widget != nullptr ? widget->style() : QApplication::style();

    if (text.isEmpty() || !shouldScroll(index, hovered) || !overflows(index)) {
        // 放得下或不该滚，就整行走主题默认绘制，选中态颜色完全跟 QSS 一致
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }

    const QRect textRect = textRectFor(index);
    const QFontMetrics metrics(opt.font);
    const int textWidth = metrics.horizontalAdvance(text);

    // 背景、悬停/选中态交给主题去画，文字留空后自己按横向偏移画
    opt.text.clear();
    style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, widget);

    const bool selected = (option.state & QStyle::State_Selected) != 0;
    const QPalette::ColorGroup group =
        (option.state & QStyle::State_Enabled) != 0 ? QPalette::Normal : QPalette::Disabled;

    painter->save();
    painter->setClipRect(textRect);
    // 跑马灯绕过基类直接 drawText，QSS 的 ::item:selected color 不会生效；
    // 选中行必须按当前主题的浅/深底色取色，否则浅色主题下白色字叠在浅色
    // 选中底色上会看不清。
    const QColor textColor = selected
        ? ThemeManager::instance().listSelectionTextColor()
        : opt.palette.color(group, QPalette::Text);
    painter->setPen(textColor);

    // 两段首尾相接，滚到末尾时无缝接回开头
    const int gap = 36;
    const int period = textWidth + gap;
    const int offset = m_phase % period;
    painter->drawText(QRect(textRect.x() - offset, textRect.y(), textWidth, textRect.height()),
                      Qt::AlignVCenter | Qt::AlignLeft, text);
    painter->drawText(
        QRect(textRect.x() - offset + period, textRect.y(), textWidth, textRect.height()),
        Qt::AlignVCenter | Qt::AlignLeft, text);
    painter->restore();
}

/// @brief 推进滚动相位并只重绘播放行与悬停行。
/// @note 定时器只要列表可见就一直跑：每次只做两三次宽度判断，开销可以忽略；
///       之前“没有超宽行就停表、等下一次 Paint 再自愈重启”的做法，一旦
///       重启条件没命中（浮层重挂、样式不触发重绘），跑马灯就会永久停住。
void MarqueeDelegate::advance()
{
    if (m_view == nullptr || !m_view->isVisible())
        return;

    // 播放行和悬停行可能不是同一行；两行都要推进，否则悬停别的行时
    // 正在播放的长标题会停住，反之亦然。
    QVector<QModelIndex> rows;
    const auto appendRow = [&rows](const QModelIndex &index) {
        if (!index.isValid())
            return;
        for (const QModelIndex &existing : std::as_const(rows)) {
            if (existing == index)
                return;
        }
        rows.append(index);
    };
    const QModelIndex playing(m_playingIndex);
    appendRow(playing.isValid() ? playing : m_view->currentIndex());
    appendRow(QModelIndex(m_hoveredIndex));
    // 光标压住的行也要推进：鼠标事件没送达时 m_hoveredIndex 可能是空的，
    // 但界面上这一行确实是悬停态。
    appendRow(cursorRow());
    if (rows.isEmpty())
        return;

    bool needsScroll = false;
    for (const QModelIndex &index : std::as_const(rows)) {
        if (overflows(index)) {
            needsScroll = true;
            break;
        }
    }
    if (!needsScroll)
        return;

    m_phase += 2;
    if (m_phase > 100000)
        m_phase = 0;
    for (const QModelIndex &index : std::as_const(rows)) {
        const QRect rect = m_view->visualRect(index).intersected(m_view->viewport()->rect());
        if (rect.isValid())
            m_view->viewport()->update(rect);
    }
}
