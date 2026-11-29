/// @file VideoTreeView.cpp
/// @brief 自绘影视播放列表的剧头折叠 chevron。
#include "ui/VideoTreeView.h"

#include <QModelIndex>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>

VideoTreeView::VideoTreeView(QWidget *parent)
    : QTreeView(parent)
{
}

/// @brief 画分支指示器：有子项的剧头画一条圆头折线，叶子行不画。
/// @param painter 视图传入的画布，已按控件坐标偏移。
/// @param rect 当前行的分支区域（宽为缩进，高为行高）。
/// @param index 当前行索引；无效或无子项时直接返回。
/// @note 全部自绘、不调用基类，因此默认三角和虚线连接线都不会出现；
///       文本/高亮颜色仍取视图当前调色板，深浅主题下都能看清。
void VideoTreeView::drawBranches(QPainter *painter, const QRect &rect, const QModelIndex &index) const
{
    if (painter == nullptr || !index.isValid() || !model()->hasChildren(index))
        return;

    const QRectF branchRect(rect);
    const qreal side = qMin(branchRect.width(), branchRect.height());
    if (side <= 2.0)
        return;

    // 与剧名左侧留一点呼吸空间，箭头不贴着文字。
    const QPointF center(branchRect.right() - side * 0.5 - 1.0, branchRect.center().y());
    const qreal arm = qMin(side * 0.34, 5.5);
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
