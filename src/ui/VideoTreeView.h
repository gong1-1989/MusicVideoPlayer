/// @file VideoTreeView.h
/// @brief 影视播放列表专用树视图：在行内自绘折叠指示器，不再使用左侧分支占位区。
#pragma once

#include <QTreeView>

class QPainter;
struct QStyleOptionViewItem;

/// @brief 只在剧头行内画折叠箭头，其它行为完全沿用 QTreeView。
/// @note 不用 QProxyStyle 包装控件样式：与 QStyleSheetStyle 叠加会递归绘制并崩溃。
class VideoTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit VideoTreeView(QWidget *parent = nullptr);

protected:
    void drawRow(QPainter *painter, const QStyleOptionViewItem &option,
                 const QModelIndex &index) const override;
};
