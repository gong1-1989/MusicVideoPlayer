/// @file PanelOverlayController.cpp
/// @brief 侧栏与底部控制条的贴边浮层/常显布局切换实现。
#include "ui/PanelOverlayController.h"

#include "settings/AppSettings.h"

#include <QBoxLayout>
#include <QCursor>
#include <QList>
#include <QPoint>
#include <QRect>
#include <QSplitter>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

namespace {

/// 把浮层控件变成真正的顶层工具窗：必须有 owner（主窗），
/// 这样 Windows 才会随主窗一起最小化/关闭，同时不占任务栏。
void makeTopLevelOverlay(QWidget *widget, QWidget *owner)
{
    if (widget == nullptr || owner == nullptr)
        return;
    widget->hide();
    widget->setParent(owner, Qt::Tool | Qt::FramelessWindowHint);
    // 侧栏/控制条 QSS 用圆角+半透明底色；顶层窗必须开逐像素透明，
    // 否则圆角外会露出系统白底，反而比原来的子控件更难看。
    widget->setAttribute(Qt::WA_TranslucentBackground, true);
    widget->setAttribute(Qt::WA_NoSystemBackground, true);
    // 贴边弹出不能把主窗焦点抢走，否则鼠标一靠边播放快捷键就失效。
    widget->setAttribute(Qt::WA_ShowWithoutActivating, true);
}

/// 把浮层控件收回普通子控件，允许重新插入布局/QSplitter。
void makeDockedWidget(QWidget *widget, QWidget *parent)
{
    if (widget == nullptr)
        return;
    widget->hide();
    widget->setParent(parent, Qt::Widget);
    widget->setAttribute(Qt::WA_TranslucentBackground, false);
    widget->setAttribute(Qt::WA_NoSystemBackground, false);
    widget->setAttribute(Qt::WA_ShowWithoutActivating, false);
}

} // namespace

/// @brief 构造浮层控制器并启动 120ms 贴边检测定时器。
/// @param ui 主窗控件集合，所有指针必须非空。
/// @param parent 父对象。
PanelOverlayController::PanelOverlayController(const PanelOverlayUi &ui, QObject *parent)
    : QObject(parent)
    , m_ui(ui)
{
    Q_ASSERT(m_ui.centralWidget != nullptr);
    Q_ASSERT(m_ui.sidebar != nullptr);
    Q_ASSERT(m_ui.stage != nullptr);
    Q_ASSERT(m_ui.transport != nullptr);
    Q_ASSERT(m_ui.rootLayout != nullptr);
    Q_ASSERT(m_ui.centerLayout != nullptr);

    // 浮层/常显切换会拆装侧栏；记住常显模式下用户拖出的宽度。
    m_sidebarLayoutWidth = AppSettings::sidebarWidth();
    m_edgeTimer = new QTimer(this);
    m_edgeTimer->setInterval(120);
    connect(m_edgeTimer, &QTimer::timeout, this, &PanelOverlayController::updateEdgePanels);
    m_edgeTimer->start();
}

/// @brief 按当前设置切换侧栏/控制条的浮层或常显状态，并同步贴边检测。
/// @note 收起时控件脱离布局、贴边计算；常显时回布局占位。
void PanelOverlayController::applyVisibility()
{
    applyVisibility(AppSettings::sidebarAutoHide(), AppSettings::controlsAutoHide());
}

/// @brief 按给定状态切换侧栏/控制条的浮层或常显，并同步贴边检测。
/// @note 收起时控件脱离布局、贴边计算；常显时回布局占位。
void PanelOverlayController::applyVisibility(bool sidebarAutoHide, bool controlsAutoHide)
{
    m_sidebarAutoHide = sidebarAutoHide;
    m_controlsAutoHide = controlsAutoHide;

    // 收起 = 浮层（贴边弹出、不参与布局）；常显 = 回布局（正常占位）
    setSidebarFloating(m_sidebarAutoHide);
    setControlsFloating(m_controlsAutoHide);

    m_sidebarPeek = false;
    m_ui.sidebar->setVisible(!m_sidebarAutoHide);
    m_ui.transport->setVisible(!m_controlsAutoHide);

    if (m_sidebarAutoHide) {
        positionSidebarOverlay();
    } else {
        // 从顶层浮层收回 splitter 时，控件还保留上一次窗口形态的几何；
        // 等本轮布局跑完再按右侧栏宽度落位，避免卡片停在半高/旧坐标。
        QTimer::singleShot(0, this, &PanelOverlayController::applySidebarDockedGeometry);
    }
    if (m_controlsAutoHide)
        positionControlOverlay();

    // 两侧都常显时没有任何贴边检测需求，停掉 120ms 定时器
    if (m_edgeDetectionEnabled && (m_sidebarAutoHide || m_controlsAutoHide)) {
        if (!m_edgeTimer->isActive())
            m_edgeTimer->start();
    } else {
        m_edgeTimer->stop();
    }

    if (m_ui.sidebar->isVisible())
        m_ui.sidebar->raise();
    if (m_ui.transport->isVisible())
        m_ui.transport->raise();
}

/// @brief 重新计算侧栏和控制条的浮层几何。
void PanelOverlayController::reposition()
{
    positionSidebarOverlay();
    positionControlOverlay();
}

/// @brief 全屏等场景临时关闭/恢复贴边检测。
/// @param enabled false 时停表；true 时按当前设置重建浮层状态。
void PanelOverlayController::setEdgeDetectionEnabled(bool enabled)
{
    if (m_edgeDetectionEnabled == enabled)
        return;
    m_edgeDetectionEnabled = enabled;
    if (!enabled) {
        m_edgeTimer->stop();
        // 侧栏浮层现在是独立顶层窗，不再随主窗隐藏；进入全屏时必须显式
        // 收起，否则它会压在黑底全屏画面上。控制条交给全屏控制器接管，
        // 不能在这里隐藏。
        if (m_sidebarFloating) {
            m_ui.sidebar->hide();
            m_sidebarPeek = false;
        }
    }

    // 全屏期间控制条归全屏窗口管理，恢复时按当前设置重新贴回主窗口
    if (enabled)
        applyVisibility();
}

/// @brief 每 120ms 检测鼠标是否贴到右边缘/底边，显示或收起浮层。
/// @note 窗口最小化/隐藏时直接返回，避免后台空转；鼠标在控制条范围或底边内时保持显示。
void PanelOverlayController::updateEdgePanels()
{
    if (!m_edgeDetectionEnabled)
        return;
    if (!m_sidebarAutoHide && !m_controlsAutoHide)
        return;

    // 最小化/隐藏时 QCursor::pos() 和窗口几何都没有意义，继续 120ms 取光标只会
    // 在后台空转；恢复显示后定时器仍在，下一拍自然继续检测。
    const QWidget *window = m_ui.centralWidget->window();
    if (window != nullptr && (!window->isVisible() || window->isMinimized()))
        return;

    const QPoint local = m_ui.centralWidget->mapFromGlobal(QCursor::pos());
    const bool inside = m_ui.centralWidget->rect().contains(local);

    // 右侧栏：鼠标贴到窗口右边缘弹出，向左移出侧栏范围就收回去。
    if (m_sidebarAutoHide) {
        if (!m_sidebarPeek && inside
            && local.x() >= m_ui.centralWidget->width() - 10) {
            positionSidebarOverlay();
            m_ui.sidebar->show();
            m_ui.sidebar->raise();
            m_sidebarPeek = true;
        } else if (m_sidebarPeek) {
            const int sidebarLeft =
                m_ui.centralWidget->width() - m_ui.sidebar->width() - 16;
            if (!inside || local.x() < sidebarLeft - 8) {
                m_ui.sidebar->hide();
                m_sidebarPeek = false;
            }
        }
    }

    // 底部控制条：贴到底边弹出，鼠标离开控制条范围就收回
    if (m_controlsAutoHide) {
        const bool controlsVisible = m_ui.transport->isVisible();
        if (!controlsVisible && inside
            && local.y() >= m_ui.centralWidget->height() - 20) {
            positionControlOverlay();
            m_ui.transport->show();
            m_ui.transport->raise();
        } else if (controlsVisible && !inside) {
            m_ui.transport->hide();
        } else if (controlsVisible) {
            const bool keepShown =
                m_controlsRect.adjusted(-8, -8, 8, 8).contains(local)
                || local.y() >= m_ui.centralWidget->height() - 20;
            if (!keepShown)
                m_ui.transport->hide();
        }
    }
}

/// @brief 侧栏在“浮层”和“布局占位”之间切换。
/// @param floating true 脱离布局并挂到主窗；false 插回 splitter 右侧。
void PanelOverlayController::setSidebarFloating(bool floating)
{
    if (floating == m_sidebarFloating)
        return;

    m_sidebarFloating = floating;
    m_sidebarPeek = false;

    if (m_ui.sidebarSplitter != nullptr) {
        if (floating) {
            // 先记下常显时的实际宽度，浮层收回去再展开仍能回到同一宽度。
            const int index = m_ui.sidebarSplitter->indexOf(m_ui.sidebar);
            if (index >= 0) {
                const int section = m_ui.sidebarSplitter->sizes().value(index, 0);
                if (section > 0)
                    m_sidebarLayoutWidth = section;
            }
            if (m_sidebarLayoutWidth <= 0)
                m_sidebarLayoutWidth = 300;
            // 真正的顶层工具窗：owner 用主窗而不是 centralWidget，
            // 这样它和主窗同生命周期，但不再生成非顶层 QWidgetWindow。
            makeTopLevelOverlay(m_ui.sidebar, m_ui.centralWidget->window());
        } else {
            makeDockedWidget(m_ui.sidebar, m_ui.sidebarSplitter);
            // 侧栏固定在 splitter 第二列（播放区右侧）；从浮层收回时不能
            // 插到索引 0，否则会跑到左侧，和启动默认布局不一致。
            if (m_ui.sidebarSplitter->indexOf(m_ui.sidebar) < 0)
                m_ui.sidebarSplitter->insertWidget(m_ui.sidebarSplitter->count(),
                                                   m_ui.sidebar);
            // 先显示，让 splitter 完成一次真实布局；宽度在下一轮事件循环里
            // 按记住的常显宽度设置，避免沿用浮层窗口的半高几何。
            m_ui.sidebar->show();
            m_ui.sidebar->raise();
            QTimer::singleShot(0, this,
                               &PanelOverlayController::applySidebarDockedGeometry);
        }
    } else if (floating) {
        // 浮层：从布局里摘出来，成为主窗的顶层工具窗，由定位函数贴边。
        m_ui.rootLayout->removeWidget(m_ui.sidebar);
        makeTopLevelOverlay(m_ui.sidebar, m_ui.centralWidget->window());
    } else {
        // 占布局：先收回普通子控件，再插回根布局末尾（播放区右侧）。
        makeDockedWidget(m_ui.sidebar, m_ui.rootLayout->parentWidget());
        m_ui.rootLayout->insertWidget(m_ui.rootLayout->count(), m_ui.sidebar);
    }

    // QSS 用 [floating="true"] 区分两种底色：浮层压画面要更实，占布局保持淡玻璃
    m_ui.sidebar->setProperty("floating", floating);
    if (QStyle *style = m_ui.sidebar->style()) {
        style->unpolish(m_ui.sidebar);
        style->polish(m_ui.sidebar);
    }
    m_ui.sidebar->update();

    positionSidebarOverlay();
}

/// @brief 侧栏回到 splitter 右侧后，等布局生效再按记住的宽度定位。
void PanelOverlayController::applySidebarDockedGeometry()
{
    if (m_sidebarFloating || m_ui.sidebarSplitter == nullptr)
        return;

    const int index = m_ui.sidebarSplitter->indexOf(m_ui.sidebar);
    const int total = m_ui.sidebarSplitter->width();
    if (index < 0 || total <= 0)
        return;

    // 收回普通子控件时必须清掉浮层窗口留下的尺寸约束，否则 splitter
    // 只能把侧栏排到它上一次的窗口高度，下方会露出主窗黑底。
    m_ui.sidebar->setMinimumHeight(0);
    m_ui.sidebar->setMaximumHeight(QWIDGETSIZE_MAX);

    const int minWidth = m_ui.sidebar->minimumWidth();
    const int maxWidth = qMax(minWidth, total - 320);
    const int preferred = m_sidebarLayoutWidth > 0 ? m_sidebarLayoutWidth : 300;
    const int width = qBound(minWidth, preferred, maxWidth);
    if (m_sidebarLayoutWidth <= 0)
        m_sidebarLayoutWidth = width;

    QList<int> sizes;
    const int count = m_ui.sidebarSplitter->count();
    sizes.reserve(count);
    for (int i = 0; i < count; ++i)
        sizes.append(i == index ? width : 0);
    int remaining = total - width;
    for (int i = 0; i < count && remaining > 0; ++i) {
        if (i == index)
            continue;
        const int share = (i == count - 1) ? remaining : remaining / (count - 1);
        sizes[i] = share;
        remaining -= share;
    }
    m_ui.sidebarSplitter->setSizes(sizes);
}

/// @brief 底部控制条在“浮层”和“布局占位”之间切换。
/// @param floating true 挂到 centralWidget 并贴舞台底边；false 回中心布局舞台下方。
void PanelOverlayController::setControlsFloating(bool floating)
{
    if (floating == m_controlsFloating)
        return;

    m_controlsFloating = floating;

    if (floating) {
        m_ui.centerLayout->removeWidget(m_ui.transport);
        makeTopLevelOverlay(m_ui.transport, m_ui.centralWidget->window());
        positionControlOverlay();
    } else {
        // 回布局时先收回普通子控件，再放回舞台下方，恢复原来的上下排布。
        // 不先清掉 Qt::Tool 标志，addWidget 后它仍然是独立窗口。
        makeDockedWidget(m_ui.transport, m_ui.centerLayout->parentWidget());
        m_ui.centerLayout->addWidget(m_ui.transport);
    }
}

/// @brief 浮层模式下把侧栏贴到 centralWidget 右上，四周留 16px。
/// @note 宽度取侧栏最小宽度，窗口更窄时才等比缩到可用宽度。
void PanelOverlayController::positionSidebarOverlay()
{
    if (!m_sidebarFloating)
        return;

    const int margin = 16;
    // 侧栏宽度由字体/标签栏算出的最小宽度为准，窗口更窄时才跟着缩。
    const int preferred = qMax(0, m_ui.sidebar->minimumWidth());
    const int width = qMin(preferred, qMax(0, m_ui.centralWidget->width() - margin * 2));
    const QRect centralGlobal(m_ui.centralWidget->mapToGlobal(QPoint(0, 0)),
                              m_ui.centralWidget->size());
    const int x = centralGlobal.right() - width - margin + 1;
    const QRect target(x, centralGlobal.top() + margin, width,
                       qMax(0, m_ui.centralWidget->height() - margin * 2));

    // 顶层工具窗的 setGeometry 用全局坐标；仍是子控件时保持原来的
    // centralWidget 相对坐标，避免其他调用路径（例如全屏切换前）错位。
    if (m_ui.sidebar->isWindow())
        m_ui.sidebar->setGeometry(target);
    else
        m_ui.sidebar->setGeometry(target.translated(-centralGlobal.topLeft()));
}

/// @brief 浮层模式下把控制条贴在舞台底部，左右各留 8px。
/// @note 高度由 sizeHint 决定，仅限制在 112..舞台高度之间，防止小窗口盖满画面；
///       同时记录 m_controlsRect 供贴边检测判断鼠标是否仍在控制条上。
void PanelOverlayController::positionControlOverlay()
{
    if (!m_controlsFloating)
        return;

    // 舞台现在挂在中心承载控件里，geometry() 是相对父控件的坐标；
    // 控制条要贴到舞台底部，先按目标父对象换算。
    const QRect stageLocal(m_ui.stage->mapTo(m_ui.centralWidget, QPoint(0, 0)),
                           m_ui.stage->size());
    const QRect stageGlobal(m_ui.stage->mapToGlobal(QPoint(0, 0)), m_ui.stage->size());
    const int margin = 8;
    // 控制条高度完全交给字号撑开的 sizeHint，不再用 150 的硬上限截断；
    // 只限制不超过舞台高度，避免小窗口浮层盖住整幅画面。
    const int maxHeight = qMax(112, stageLocal.height() - margin * 2);
    const int height = qBound(112, m_ui.transport->sizeHint().height(), maxHeight);
    const QRect targetLocal(stageLocal.left() + margin,
                            stageLocal.bottom() - height - margin,
                            qMax(0, stageLocal.width() - margin * 2), height);
    const QRect targetGlobal(stageGlobal.left() + margin,
                             stageGlobal.bottom() - height - margin,
                             qMax(0, stageGlobal.width() - margin * 2), height);
    m_controlsRect = targetLocal;
    if (m_ui.transport->isWindow())
        m_ui.transport->setGeometry(targetGlobal);
    else
        m_ui.transport->setGeometry(targetLocal);
    m_ui.transport->raise();
}
