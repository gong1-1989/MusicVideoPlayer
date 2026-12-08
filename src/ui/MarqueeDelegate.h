#ifndef MARQUEEWDELEGATE_H
#define MARQUEEWDELEGATE_H

#include <QRect>
#include <QStyledItemDelegate>
#include <QTimer>

class QAbstractItemView;
class QModelIndex;

/// 列表行文字横向滚动：任何一行放不下就滚动，不再依赖悬停或当前行。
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
    /// 上一帧是否有行放不下。paint 里置位、advance 里消费：没有超宽行时
    /// 定时器只做一次空转判断，不为“所有行都放得下”的列表每 40ms 重绘。
    mutable bool m_overflowTick = false;
    int m_phase = 0;
};

#endif // MARQUEEWDELEGATE_H
