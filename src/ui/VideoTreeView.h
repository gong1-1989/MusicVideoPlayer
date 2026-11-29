/// @file VideoTreeView.h
/// @brief 影视播放列表专用树视图：自绘折叠指示器，替换 Fusion 默认的实心三角。
#pragma once

#include <QTreeView>

class QPainter;

/// @brief 只改分支绘制，其它行为完全沿用 QTreeView。
/// @note 不用 QProxyStyle 包装控件样式：与 QStyleSheetStyle 叠加会递归绘制并崩溃。
class VideoTreeView : public QTreeView
{
    Q_OBJECT

public:
    explicit VideoTreeView(QWidget *parent = nullptr);

protected:
    void drawBranches(QPainter *painter, const QRect &rect, const QModelIndex &index) const override;
};
