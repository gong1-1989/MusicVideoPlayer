#ifndef MARQUEEWDELEGATE_H
#define MARQUEEWDELEGATE_H

#include <QPersistentModelIndex>
#include <QRect>
#include <QStyledItemDelegate>
#include <QTimer>

class QAbstractItemView;
class QModelIndex;

/// 列表行文字横向滚动：只滚“当前行（播放同步会把当前行落到正在播放的条目）”
/// 与“鼠标悬停行”，其余行保持省略号，避免整列文字同时晃动。
/// 独立成组件，避免这类纯绘制逻辑继续堆在主窗里。
class MarqueeDelegate : public QStyledItemDelegate
{
public:
    explicit MarqueeDelegate(QAbstractItemView *view);

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;

private:
    void advance();
    /// 用和 paint 完全相同的样式选项计算文本矩形，避免 QSS padding 下
    /// advance 认为放得下、paint 却已经裁切，导致某些列表（音乐 QListView）
    /// 永远不推进相位。
    QRect textRectFor(const QModelIndex &index) const;

    QAbstractItemView *m_view = nullptr;
    QTimer m_timer;
    /// 树形列表里不同父节点下的 index.row() 会重复，必须按 index 而不是行号
    /// 记住悬停项，否则展开剧集后跑马灯会错到另一行。
    QPersistentModelIndex m_hoveredIndex;
    int m_phase = 0;
};

#endif // MARQUEEWDELEGATE_H
