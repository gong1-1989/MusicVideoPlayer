/// @file ThemeManager.cpp
/// @brief 主题元数据、QSS 加载与字号缩放实现。
#include "ui/ThemeManager.h"

#include "ui/WindowChrome.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QFile>
#include <QLoggingCategory>
#include <QPalette>
#include <QRegularExpression>
#include <QWidget>

Q_LOGGING_CATEGORY(lcTheme, "mvp.ui.theme")

/// @brief 返回进程级单例。
/// @note 主题是全局状态，所有窗口共用同一份当前主题。
ThemeManager &ThemeManager::instance()
{
    static ThemeManager manager;
    return manager;
}

/// @brief 构造内置主题表。
/// @note QSS 只负责静态样式；fadeColor/accentColor/stageBorder 供自绘控件取色。
ThemeManager::ThemeManager()
{
    m_themes = {
        {QStringLiteral("dark"), QStringLiteral("深色梦幻"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26), QColor(0x6f, 0xe6, 0xff),
         QColor(120, 170, 235, 60)},
        {QStringLiteral("light"), QStringLiteral("轻快明亮梦幻"),
         QStringLiteral(":/themes/light.qss"), QColor(0xfd, 0xfc, 0xff), QColor(0x6a, 0x4b, 0xff),
         QColor(120, 130, 220, 70)},
    };
    m_currentId = m_themes.isEmpty() ? QString() : m_themes.first().id;

    // 弹层的 QComboBoxPrivateContainer 是运行时才创建的独立顶层窗口；
    // 在 Polish/Show 时补一次调色板，能覆盖启动后才创建的下拉框。
    if (qApp != nullptr)
        qApp->installEventFilter(this);
}

/// @brief 退出时解除全局事件过滤，避免 QApplication 先销毁后留下悬空过滤器。
ThemeManager::~ThemeManager()
{
    if (qApp != nullptr)
        qApp->removeEventFilter(this);
}

/// @brief 监听下拉框的创建/显示，给运行时新建的弹层补主题。
/// @note 只处理 Polish/Show，不拦截事件本身，避免影响下拉框正常交互。
bool ThemeManager::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Polish || event->type() == QEvent::Show) {
        if (QComboBox *combo = qobject_cast<QComboBox *>(watched))
            applyComboBoxTheme(combo);
    }
    return QObject::eventFilter(watched, event);
}

/// @brief 按 id 查找主题；未知 id 回落到第一个内置主题。
ThemeInfo ThemeManager::find(const QString &id) const
{
    for (const ThemeInfo &theme : m_themes) {
        if (theme.id == id)
            return theme;
    }
    return m_themes.isEmpty() ? ThemeInfo{} : m_themes.first();
}

/// @brief 返回当前生效主题的元数据。
ThemeInfo ThemeManager::current() const
{
    return find(m_currentId);
}

/// @brief 加载指定主题的 QSS，按当前字号缩放后应用到 QApplication。
/// @return 样式文件缺失或读取失败返回 false，并保留当前样式。
/// @note 只有成功读到 QSS 才更新 m_currentId 并发出 themeChanged，避免
///       界面切到半成品主题。
bool ThemeManager::apply(const QString &id)
{
    const ThemeInfo theme = find(id);

    QFile file(theme.qssPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qCWarning(lcTheme) << "主题样式文件缺失：" << theme.qssPath;
        return false;
    }

    const QString styleSheet = ThemeManager::scaledStyleSheet(
        QString::fromUtf8(file.readAll()), AppSettings::uiFontSizePx());
    // 先切 m_currentId，随后补下拉框弹层时 applyComboBoxTheme 才能取到新主题。
    m_currentId = theme.id;
    if (qApp != nullptr) {
        qApp->setStyleSheet(styleSheet);
        // 全局 QSS 对 QComboBoxPrivateContainer 的命中在不同平台不一致；
        // 对已存在的下拉框逐个补写弹层调色板，运行时新建的由 eventFilter 兜底。
        const QList<QWidget *> widgets = QApplication::allWidgets();
        for (QWidget *widget : widgets) {
            if (QComboBox *combo = qobject_cast<QComboBox *>(widget))
                applyComboBoxTheme(combo);
        }
    }

    qCInfo(lcTheme) << "已应用主题：" << theme.id
                    << "界面字号：" << AppSettings::uiFontSizePx() << "px";
    emit themeChanged(theme);
    return true;
}

/// @brief 按基础字号缩放 QSS 中所有 font-size: Npx。
/// @param qss 原始样式表。
/// @param basePx 用户选择的界面基础字号，内部夹到 9..20。
/// @return 调整后的样式表；basePx 为 13 时原样返回。
/// @note 采用相对差值而不是统一替换，保留正文/辅助文字之间的层级差。
QString ThemeManager::scaledStyleSheet(const QString &qss, int basePx)
{
    const int bounded = qBound(9, basePx, 20);
    // 主题以 13px 为正文基准；用户选 15px 时，12/11px 的辅助文字也同步上移 2px，
    // 保持“正文/辅助文字”的层级差，而不是把所有字号粗暴拉成同一个值。
    const int delta = bounded - 13;
    if (delta == 0)
        return qss;

    QRegularExpression expression(QStringLiteral("font-size\\s*:\\s*(\\d+)\\s*px"));
    QString scaled;
    int cursor = 0;
    auto matches = expression.globalMatch(qss);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        scaled += qss.mid(cursor, match.capturedStart() - cursor);
        const int sourcePx = match.captured(1).toInt();
        const int targetPx = qMax(9, sourcePx + delta);
        scaled += QStringLiteral("font-size: %1px").arg(targetPx);
        cursor = match.capturedEnd();
    }
    scaled += qss.mid(cursor);
    return scaled;
}

/// @brief 给 QComboBox 弹层直接写入当前主题的底色、文字和选中态。
/// @param combo 目标下拉框；为空或弹层视图尚未创建时直接返回。
/// @note 不依赖 QSS 后代选择器是否命中 QComboBoxPrivateContainer：
///       1) 弹层视图和 viewport 都写入 QPalette，Fusion 不会再拿白底绘制；
///       2) 视图使用局部样式表，覆盖全局 QListView 的 transparent；
///       3) 容器窗口本身写入不透明底色，杜绝透明后露出系统白窗。
void ThemeManager::applyComboBoxTheme(QComboBox *combo) const
{
    if (combo == nullptr)
        return;
    QAbstractItemView *view = combo->view();
    if (view == nullptr || view->viewport() == nullptr)
        return;

    const bool dark = current().fadeColor.lightness() < 128;
    const QColor background = dark ? QColor(0x14, 0x12, 0x2e) : QColor(0xff, 0xff, 0xff);
    const QColor text = dark ? QColor(0xe6, 0xec, 0xff) : QColor(0x2b, 0x2b, 0x45);
    const QColor border = dark ? QColor(0x45, 0x3f, 0x78) : QColor(0xd8, 0xd2, 0xf2);
    const QColor hover = dark ? QColor(0x23, 0x20, 0x4a) : QColor(0xf1, 0xed, 0xff);
    const QColor selected = dark ? QColor(0x4b, 0x3f, 0xbf) : QColor(0xe6, 0xe0, 0xff);
    const QColor selectedText = dark ? QColor(Qt::white) : text;

    QPalette palette = view->palette();
    palette.setColor(QPalette::Base, background);
    palette.setColor(QPalette::Window, background);
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Highlight, selected);
    palette.setColor(QPalette::HighlightedText, selectedText);
    view->setPalette(palette);
    view->viewport()->setPalette(palette);
    view->viewport()->setAutoFillBackground(true);

    view->setStyleSheet(QStringLiteral(
        "QAbstractItemView {"
        "  background-color: %1;"
        "  color: %2;"
        "  border: 1px solid %3;"
        "  border-radius: 10px;"
        "  outline: 0;"
        "  padding: 4px;"
        "  selection-background-color: %4;"
        "  selection-color: %5;"
        "}"
        "QAbstractItemView::item {"
        "  min-height: 24px;"
        "  padding: 4px 8px;"
        "  background-color: transparent;"
        "  color: %2;"
        "}"
        "QAbstractItemView::item:hover {"
        "  background-color: %6;"
        "  color: %2;"
        "}"
        "QAbstractItemView::item:selected {"
        "  background-color: %4;"
        "  color: %5;"
        "}")
        .arg(background.name(), text.name(), border.name(), selected.name(),
             selectedText.name(), hover.name()));

    // QComboBoxPrivateContainer 是弹层的黑底宿主；它默认透明时会露出
    // Fusion 为顶层窗口准备的白色背景，这正是截图里白底浅字的来源。
    QWidget *container = view->parentWidget();
    if (container != nullptr
        && QLatin1String(container->metaObject()->className())
               == QLatin1String("QComboBoxPrivateContainer")) {
        container->setAutoFillBackground(true);
        QPalette containerPalette = container->palette();
        containerPalette.setColor(QPalette::Window, background);
        containerPalette.setColor(QPalette::Base, background);
        container->setPalette(containerPalette);
        container->setStyleSheet(
            QStringLiteral("background-color: %1;").arg(background.name()));
    }
}

/// @brief 按 AppSettings 中保存的主题 id 应用主题。
bool ThemeManager::applySaved()
{
    return apply(AppSettings::themeId());
}

/// @brief 给窗口原生标题栏套用当前主题的明暗与配色。
/// @param window 目标窗口；内部按 fadeColor 亮度判断深/浅色。
/// @note 仅在 Windows 生效，其他平台由 WindowChrome 空实现。
void ThemeManager::applyWindowChrome(QWidget *window) const
{
    const ThemeInfo theme = current();
    const bool dark = theme.fadeColor.lightness() < 128;
    // 标题栏底色跟面板底色一致，标题文字用与主题正文接近的浅/深色
    const QColor text = dark ? QColor(0xdd, 0xe4, 0xff) : QColor(0x33, 0x33, 0x4f);
    WindowChrome::apply(window, dark, theme.fadeColor, text);
}
