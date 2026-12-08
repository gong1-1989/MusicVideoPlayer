/// @file MarqueeDelegate.cpp
/// @brief 列表行文字跑马灯委托实现。
#include "ui/MarqueeDelegate.h"
#include "ui/ThemeManager.h"

#include <QApplication>
#include <QAbstractItemView>
#include <QEvent>
#include <QFontMetrics>
#include <QModelIndex>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionViewItem>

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
    m_view->viewport()->installEventFilter(this);
}

/// @brief 列表隐藏时停表，重新可见时重启，避免后台空转。
/// @note 增补 Paint 自愈：浮层侧栏把 viewport 重新挂到顶层窗口时，个别平台
///       组合下收不到 Show 事件，定时器会一直停着，表现为“跑马灯突然没了”。
///       只要 viewport 还在画、控件可见，就补一次启动。
bool MarqueeDelegate::eventFilter(QObject *object, QEvent *event)
{
    if (object == m_view->viewport()) {
        if (event->type() == QEvent::Hide || event->type() == QEvent::HideToParent) {
            m_timer.stop();
        } else if (event->type() == QEvent::Show || event->type() == QEvent::ShowToParent
                   || event->type() == QEvent::Paint) {
            if (!m_timer.isActive() && m_view->isVisible())
                m_timer.start();
        }
    }
    return QStyledItemDelegate::eventFilter(object, event);
}

/// @brief 绘制列表行；文本放不下就横向滚动，与悬停、当前行无关。
/// @note 未滚动的情况完全交给基类/QSS，保证选中色与主题一致；
///       滚动时背景仍由样式绘制，文字按相位横向偏移并双份拼接实现无缝循环。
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

    if (textRect.isEmpty() || text.isEmpty() || textWidth <= textRect.width()) {
        // 放得下就整行走主题默认绘制，选中态颜色完全跟 QSS 一致
        QStyledItemDelegate::paint(painter, option, index);
        return;
    }
    // 有超宽行才需要推进相位；advance 读这个标志，避免“全是短标题”的列表
    // 每 40ms 白跑一次全量重绘。
    m_overflowTick = true;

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
    // 每行按自身行号错开相位：否则一屏里所有超宽行会像整块一起平移，
    // 看起来是页面在晃而不是文字在跑。
    const int seed = index.row() + (index.parent().isValid() ? index.parent().row() * 7 : 0);
    const int offset = (m_phase + seed * 11) % period;
    painter->drawText(QRect(textRect.x() - offset, textRect.y(), textWidth, textRect.height()),
                      Qt::AlignVCenter | Qt::AlignLeft, text);
    painter->drawText(
        QRect(textRect.x() - offset + period, textRect.y(), textWidth, textRect.height()),
        Qt::AlignVCenter | Qt::AlignLeft, text);
    painter->restore();
}

/// @brief 推进滚动相位并重绘列表可视区。
/// @note 相位只在上一帧确实存在超宽行时推进；超过 100000 归零，避免整数无限增长。
void MarqueeDelegate::advance()
{
    if (m_view == nullptr || !m_view->isVisible())
        return;
    if (!m_overflowTick)
        return;

    // 消费标志：下一帧重绘时若已经没有超宽行（例如拉宽窗口），就自然停下
    m_overflowTick = false;

    m_phase += 2;
    if (m_phase > 100000)
        m_phase = 0;
    // 超宽行可能不止一行，且不再受“当前行/悬停行”限制，直接重绘可视区；
    // 数量级只有一屏的行数，40ms 一次的开销远低于逐行查找再 update。
    m_view->viewport()->update();
}
