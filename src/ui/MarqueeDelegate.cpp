/// @file MarqueeDelegate.cpp
/// @brief 列表行文字跑马灯委托实现。
#include "ui/MarqueeDelegate.h"
#include "ui/ThemeManager.h"

#include <QApplication>
#include <QAbstractItemView>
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
/// @note 音乐 QListView 与影视 QTreeView 的 item padding 不同；之前 advance
///       用 visualRect().width()-24 粗估，QSS 实际文本区更窄时会得出“放得下”
///       的错误结论，于是 40ms 定时器一直不推进。这里统一按 SE_ItemViewItemText
///       真实矩形判断。
QRect MarqueeDelegate::textRectFor(const QModelIndex &index) const
{
    if (!index.isValid() || m_view == nullptr)
        return QRect();

    QStyleOptionViewItem opt;
    opt.initFrom(m_view);
    opt.widget = m_view;
    opt.rect = m_view->visualRect(index);
    opt.state |= QStyle::State_Enabled;
    initStyleOption(&opt, index);

    QStyle *style = m_view->style() != nullptr ? m_view->style() : QApplication::style();
    QRect textRect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, m_view);
    // 部分样式（尤其 QStyleSheetStyle 接管 QListView 时）对
    // SE_ItemViewItemText 返回空矩形；这时退回行矩形并手工扣掉 QSS 的
    // 左右 padding，避免跑马灯因为“文本区为空”而永远走基类的省略号绘制。
    if (!textRect.isValid())
        textRect = opt.rect.adjusted(10, 0, -10, 0);
    // QStyleSheetStyle 在部分 QListView 上会按控件宽度返回文本区，而不是按
    // 当前 item 的 visualRect；必须再和 viewport 求交，否则列表被侧栏裁窄后
    // 仍会误判“文字放得下”，跑马灯永远不推进。
    return textRect.intersected(m_view->viewport()->rect());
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

/// @brief 跟踪悬停行，并在列表隐藏时停表、重新可见时重启。
/// @note 增补 Paint 自愈：浮层侧栏把 viewport 重新挂到顶层窗口时，个别平台
///       组合下收不到 Show 事件，定时器会一直停着，表现为“跑马灯突然没了”。
///       只要 viewport 还在画、控件可见，就补一次启动。
bool MarqueeDelegate::eventFilter(QObject *object, QEvent *event)
{
    if (object == m_view->viewport()) {
        if (event->type() == QEvent::MouseMove) {
            m_hoveredIndex = m_view->indexAt(static_cast<QMouseEvent *>(event)
                                                 ->position()
                                                 .toPoint());
            // 定时器在没有超宽标题时会自停；鼠标移到新的长标题行必须主动
            // 重启，不能指望样式一定会为 hover 触发重绘。
            if (!m_timer.isActive() && m_view->isVisible())
                m_timer.start();
        } else if (event->type() == QEvent::Leave) {
            m_hoveredIndex = QPersistentModelIndex();
        } else if (event->type() == QEvent::Hide || event->type() == QEvent::HideToParent) {
            m_timer.stop();
        } else if (event->type() == QEvent::Show || event->type() == QEvent::ShowToParent
                   || event->type() == QEvent::Paint) {
            if (!m_timer.isActive() && m_view->isVisible())
                m_timer.start();
        }
    }
    return QStyledItemDelegate::eventFilter(object, event);
}

/// @brief 绘制列表行；只有当前行或悬停行且文本超宽时才走跑马灯。
/// @note 当前行由 PlaylistController::selectSourceRow 在每次切歌时同步到
///       正在播放的条目（含自动下一首），因此“当前行”就是“正在播放的行”。
///       未滚动时完全交给基类/QSS，保证选中色与主题一致。
void MarqueeDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option,
                            const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);

    const QString text = opt.text;
    const QWidget *widget = opt.widget;
    QStyle *style = widget != nullptr ? widget->style() : QApplication::style();

    const QFontMetrics metrics(opt.font);
    const QRect textRect = textRectFor(index);
    const int textWidth = metrics.horizontalAdvance(text);
    const bool scrollRow =
        index == m_view->currentIndex() || index == m_hoveredIndex;

    if (textRect.isEmpty() || text.isEmpty() || !scrollRow
        || textWidth <= textRect.width()) {
        // 放得下或不该滚，就整行走主题默认绘制，选中态颜色完全跟 QSS 一致
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }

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

/// @brief 推进滚动相位并只重绘当前行与悬停行。
/// @note 两行都放得下时只做两次宽度判断，不推进、不重绘；
///       相位超过 100000 归零，避免整数无限增长。
void MarqueeDelegate::advance()
{
    if (m_view == nullptr || !m_view->isVisible())
        return;

    // 当前行和悬停行可能不是同一行；两行都要推进，否则悬停别的行时
    // 当前播放的长标题会停住，反之亦然。
    QVector<QModelIndex> rows;
    const QModelIndex current = m_view->currentIndex();
    if (current.isValid())
        rows.append(current);
    if (m_hoveredIndex.isValid()) {
        const QModelIndex hovered(m_hoveredIndex);
        if (hovered.isValid() && hovered != current)
            rows.append(hovered);
    }
    if (rows.isEmpty())
        return;

    const QFontMetrics metrics(m_view->font());
    bool needsScroll = false;
    for (const QModelIndex &index : std::as_const(rows)) {
        const QRect textRect = textRectFor(index);
        if (textRect.isEmpty())
            continue;
        if (metrics.horizontalAdvance(index.data(Qt::DisplayRole).toString())
            > textRect.width()) {
            needsScroll = true;
            break;
        }
    }
    // 两行都放得下就不用动，省掉无意义的重绘；同时停表，等下一次真实重绘
    // （悬停、选中、换行、数据变化都会触发 Paint）再由 eventFilter 自愈重启。
    // 这样没有超宽标题的列表不再每 40ms 空转一次。
    if (!needsScroll) {
        m_timer.stop();
        return;
    }

    m_phase += 2;
    if (m_phase > 100000)
        m_phase = 0;
    for (const QModelIndex &index : std::as_const(rows)) {
        const QRect rect = m_view->visualRect(index);
        if (rect.isValid())
            m_view->viewport()->update(rect);
    }
}
