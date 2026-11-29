/// @file VideoTreeView.cpp
/// @brief 自绘影视播放列表的剧头折叠 chevron。
#include "ui/VideoTreeView.h"

#include <QModelIndex>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QStyleOptionViewItem>

VideoTreeView::VideoTreeView(QWidget *parent)
    : QTreeView(parent)
{
}

/// @brief 先让基类画完整行，再在剧头行左侧的行内留白处画圆头折线。
/// @param painter 视图传入的画布，已按控件坐标偏移。
/// @param option 行绘制参数；基类照常绘制选中背景与文字。
/// @param index 当前行索引；叶子行没有子项，不画箭头。
/// @note 分支区已由调用方关闭（rootIsDecorated=false、indentation=0），
///       因此不会再有 Fusion 用 QPalette::Base 填充的白色占位块；箭头改画在
///       行内 padding-left 预留的空白里，选中态也不会产生独立色块。
void VideoTreeView::drawRow(QPainter *painter, const QStyleOptionViewItem &option,
                            const QModelIndex &index) const
{
    QTreeView::drawRow(painter, option, index);

    if (painter == nullptr || !index.isValid() || !model()->hasChildren(index))
        return;

    const QRect rowRect = visualRect(index);
    if (!rowRect.isValid())
        return;

    const qreal side = qMin(16.0, static_cast<qreal>(rowRect.height()));
    if (side <= 2.0)
        return;

    // 行内左侧预留 padding-left 24px，箭头中心放在第 12px，和剧名保持间距。
    const QPointF center(rowRect.left() + 12.0, rowRect.center().y());
    const qreal arm = qMin(side * 0.34, 5.0);
    const bool expanded = isExpanded(index);

    QColor color = palette().color(QPalette::Text);
    if (selectionModel() != nullptr && selectionModel()->isSelected(index))
        color = palette().color(QPalette::HighlightedText);
    color.setAlpha(210);

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    QPen pen(color);
    pen.setWidthF(2.0);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter->setPen(pen);

    QPainterPath chevron;
    if (expanded) {
        // 展开：朝下
        chevron.moveTo(center.x() - arm, center.y() - arm * 0.55);
        chevron.lineTo(center.x(), center.y() + arm * 0.55);
        chevron.lineTo(center.x() + arm, center.y() - arm * 0.55);
    } else {
        // 收起：朝右
        chevron.moveTo(center.x() - arm * 0.55, center.y() - arm);
        chevron.lineTo(center.x() + arm * 0.55, center.y());
        chevron.lineTo(center.x() - arm * 0.55, center.y() + arm);
    }
    painter->drawPath(chevron);
    painter->restore();
}
