#ifndef MARQUEEWDELEGATE_H
#define MARQUEEWDELEGATE_H

#include <QPersistentModelIndex>
#include <QRect>
#include <QStyledItemDelegate>
#include <QTimer>

class QAbstractItemView;
class QModelIndex;
class QStyleOptionViewItem;

/// 列表行文字横向滚动：只滚“正在播放的行”与“鼠标悬停行”，其余行保持省略号。
/// 独立成组件，避免这类纯绘制逻辑继续堆在主窗里。
/// @note “正在播放行”由外部通过 setPlayingIndex() 同步，不再依赖视图的
///       currentIndex：用户点选别的行时 currentIndex 会跟着走，若只认它，
///       正在播放那一行就会莫名其妙停住。
class MarqueeDelegate : public QStyledItemDelegate
{
public:
    explicit MarqueeDelegate(QAbstractItemView *view);

    /// @brief 外部同步“正在播放的条目”所在索引。
    /// @param index 目标行；无效索引表示当前没有播放条目。
    void setPlayingIndex(const QModelIndex &index);

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;

private:
    void advance();
    /// 该行是否应该滚动：正在播放、鼠标悬停，或（兜底）视图当前行。
    bool shouldScroll(const QModelIndex &index, bool mouseOver) const;
    /// 文字是否超出该行可用宽度。advance 与 paint 共用同一套度量，
    /// 避免一边认为放得下、另一边已经裁切。
    bool overflows(const QModelIndex &index) const;
    /// 用和 paint 完全相同的样式选项计算文本矩形，避免 QSS padding 下
    /// advance 认为放得下、paint 却已经裁切，导致某些列表（音乐 QListView）
    /// 永远不推进相位。
    QRect textRectFor(const QModelIndex &index) const;
    /// 记录悬停行并只重绘受影响的两行（旧行与新行）。
    /// @note 悬停改成“鼠标事件优先、样式状态兜底”：只在两者都不可用时才退回
    ///       paint 里的 State_MouseOver，避免事件与状态互相清掉对方的记录。
    void setHoveredIndex(const QModelIndex &index) const;

    QAbstractItemView *m_view = nullptr;
    QTimer m_timer;
    /// 树形列表里不同父节点下的 index.row() 会重复，必须按 index 而不是行号
    /// 记住悬停项，否则展开剧集后跑马灯会错到另一行。
    mutable QPersistentModelIndex m_hoveredIndex;
    /// 正在播放的条目。主窗每次切歌同步，用户点选别的行不会把它带走。
    QPersistentModelIndex m_playingIndex;
    /** 是否已经通过 viewport 的鼠标事件拿到过悬停信息。拿到过之后就以事件为准，
        paint 里的样式状态不再反向清空悬停行（否则两者会互相擦除，
        悬停行只滚一帧就停）。 */
    mutable bool m_hoverFromEvents = false;
    mutable int m_phase = 0;
};

#endif // MARQUEEWDELEGATE_H
