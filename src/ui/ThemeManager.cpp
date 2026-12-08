/// @file ThemeManager.cpp
/// @brief 主题元数据、QSS 加载与字号缩放实现。
#include "ui/ThemeManager.h"
#include "util/Logging.h"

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

namespace {

/// @brief 把强调色按比例叠到面板底色上，用于生成弹层悬停/边框等过渡色。
QColor blendColor(const QColor &base, const QColor &overlay, qreal overlayRatio)
{
    const qreal ratio = qBound<qreal>(0.0, overlayRatio, 1.0);
    return QColor(qRound(base.red() * (1.0 - ratio) + overlay.red() * ratio),
                  qRound(base.green() * (1.0 - ratio) + overlay.green() * ratio),
                  qRound(base.blue() * (1.0 - ratio) + overlay.blue() * ratio));
}

/// @brief 生成 QSS 支持的 rgba(r, g, b, a%) 字符串。
QString rgbaCss(const QColor &color, int alphaPercent)
{
    return QStringLiteral("rgba(%1, %2, %3, %4%)")
        .arg(color.red())
        .arg(color.green())
        .arg(color.blue())
        .arg(qBound(0, alphaPercent, 100));
}
/// @brief 按主题生成全局 QPalette。
/// @note 只负责 QSS 覆盖不到的绘制：滚动条箭头、未命中选择器的容器底、
///       部分仍按调色板绘制的原生控件。颜色全部由 ThemeInfo 派生，
///       不再维护第二份配色表，切主题时不会出现残留的系统浅色底。
QPalette buildPalette(const ThemeInfo &theme, const QColor &selectionText)
{
    const bool lightSurface = theme.fadeColor.lightness() >= 128;
    const QColor window = theme.fadeColor;
    const QColor base = theme.panelColor.isValid()
                            ? theme.panelColor
                            : window.lighter(lightSurface ? 106 : 118);
    const QColor button = window.lighter(lightSurface ? 102 : 112);
    const QColor text = theme.textColor.isValid()
                            ? theme.textColor
                            : (lightSurface ? QColor(0x2b, 0x3b, 0x45)
                                            : QColor(0xdf, 0xe4, 0xff));
    const QColor disabledText = blendColor(text, window, 0.55);

    QPalette palette;
    palette.setColor(QPalette::Window, window);
    palette.setColor(QPalette::WindowText, text);
    palette.setColor(QPalette::Base, base);
    palette.setColor(QPalette::AlternateBase, base.lighter(lightSurface ? 97 : 108));
    palette.setColor(QPalette::Text, text);
    palette.setColor(QPalette::Button, button);
    palette.setColor(QPalette::ButtonText, text);
    palette.setColor(QPalette::ToolTipBase, base);
    palette.setColor(QPalette::ToolTipText, text);
    palette.setColor(QPalette::Highlight, theme.accentColor);
    palette.setColor(QPalette::HighlightedText, selectionText);
    palette.setColor(QPalette::Link, theme.accentColor);
    palette.setColor(QPalette::PlaceholderText, blendColor(text, window, 0.45));

    for (QPalette::ColorRole role :
         {QPalette::WindowText, QPalette::Text, QPalette::ButtonText}) {
        palette.setColor(QPalette::Disabled, role, disabledText);
    }
    palette.setColor(QPalette::Disabled, QPalette::Base, blendColor(base, window, 0.25));
    palette.setColor(QPalette::Disabled, QPalette::Button, blendColor(button, window, 0.25));
    palette.setColor(QPalette::Disabled, QPalette::Highlight,
                     blendColor(theme.accentColor, window, 0.55));
    return palette;
}

} // namespace

/// @brief 返回进程级单例。
/// @note 主题是全局状态，所有窗口共用同一份当前主题。
ThemeManager &ThemeManager::instance()
{
    static ThemeManager manager;
    return manager;
}

/// @brief 构造内置主题表。
/// @note QSS 只负责静态样式；fadeColor/accentColor/stageBorder 供自绘控件取色。
///       主题完全内置在 qrc 里，启动阶段不访问任何外部文件。
ThemeManager::ThemeManager()
{
    m_themes = builtinThemes();
    m_currentId = m_themes.isEmpty() ? QString() : m_themes.first().id;

    // 弹层的 QComboBoxPrivateContainer 是运行时才创建的独立顶层窗口；
    // 在 Polish/Show 时补一次调色板，能覆盖启动后才创建的下拉框。
    if (qApp != nullptr)
        qApp->installEventFilter(this);
}

/// @brief 内置主题基线：QSS 全在 qrc 里，保证用户目录被删空也能正常启动。
QVector<ThemeInfo> ThemeManager::builtinThemes()
{
    // 只保留四套完整主题：深色冷、深色暖、浅色冷、浅色暖。每套都有自己的
    // QSS（底色、边框、按钮、悬停全配套），动感视图配色由 stagePalette 指定。
    return {
        {QStringLiteral("dark"), QStringLiteral("深色·夜潮青紫"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26),
         QColor(0x6f, 0xe6, 0xff), QColor(120, 170, 235, 60), 0,
         QColor(0xdf, 0xe4, 0xff), QColor(0x17, 0x1a, 0x30),
         QColor(0xe0, 0x6c, 0x75), QColor(0xd1, 0x9a, 0x66),
         QColor(0x98, 0xc3, 0x79), QColor(0x61, 0xaf, 0xef),
         QColor(0xff, 0x6b, 0x92)},
        {QStringLiteral("amber"), QStringLiteral("深色·暮金琥珀"),
         QStringLiteral(":/themes/amber.qss"), QColor(0x1a, 0x12, 0x10),
         QColor(0xff, 0xa9, 0x4d), QColor(255, 169, 77, 60), 1,
         QColor(0xf5, 0xea, 0xd9), QColor(0x24, 0x1a, 0x15),
         QColor(0xe8, 0x70, 0x6a), QColor(0xe0, 0xa9, 0x5c),
         QColor(0x9f, 0xca, 0x72), QColor(0x6f, 0xb3, 0xe8),
         QColor(0xff, 0x8f, 0x9f)},
        {QStringLiteral("blue"), QStringLiteral("浅色·冰川蓝"),
         QStringLiteral(":/themes/blue.qss"), QColor(0xe8, 0xf7, 0xff),
         QColor(0x21, 0x78, 0xac), QColor(33, 120, 172, 70), 0,
         QColor(0x2b, 0x3b, 0x45), QColor(0xff, 0xff, 0xff),
         QColor(0xc9, 0x45, 0x5a), QColor(0xa9, 0x75, 0x1f),
         QColor(0x3d, 0x8b, 0x57), QColor(0x2f, 0x74, 0xc0),
         QColor(0xd1, 0x47, 0x7f)},
        {QStringLiteral("pink"), QStringLiteral("浅色·樱粉"),
         QStringLiteral(":/themes/pink.qss"), QColor(0xff, 0xf6, 0xfa),
         QColor(0xe8, 0x5f, 0xae), QColor(232, 95, 174, 70), 1,
         QColor(0x48, 0x28, 0x38), QColor(0xff, 0xff, 0xff),
         QColor(0xc9, 0x4a, 0x63), QColor(0xb0, 0x78, 0x1f),
         QColor(0x3f, 0x8f, 0x66), QColor(0x4a, 0x74, 0xb8),
         QColor(0xe8, 0x5f, 0xae)},
    };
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

/// @brief 返回列表选中行的可读文字色。
/// @note 浅色主题的选中底色是低透明度强调色叠在浅色面板上，必须使用深色字；
///       深色主题继续使用白字。按当前主题的 fadeColor/accentColor 估算选中
///       底色，再按亮度选择，避免跑马灯委托绕过 QSS 后固定用 HighlightedText。
QColor ThemeManager::listSelectionTextColor() const
{
    const ThemeInfo theme = current();
    const qreal accentRatio = theme.fadeColor.lightness() > 128 ? 0.22 : 0.50;
    const QColor selectionBackground = blendColor(theme.fadeColor, theme.accentColor,
                                                  accentRatio);
    return selectionBackground.lightness() > 140 ? QColor(30, 30, 45)
                                                 : QColor(255, 255, 255);
}

/// @brief 把固定语义色调到当前底色上可读的亮度。
/// @note 只改 HSL 亮度，保留色相/饱和度：深色主题提亮到 0.66 以上，浅色主题
///       压到 0.40 以下，保证状态文字在两种底色上都有足够对比。
QColor ThemeManager::readableOnSurface(const QColor &base) const
{
    const bool lightSurface = current().fadeColor.lightness() >= 128;
    QColor color = base;
    float hue = 0.0f;
    float saturation = 0.0f;
    float lightness = 0.0f;
    float alpha = 0.0f;
    color.getHslF(&hue, &saturation, &lightness, &alpha);
    const float target = lightSurface ? 0.34f : 0.72f;
    color.setHslF(hue, saturation, target, 1.0f);
    return color;
}

/// @brief 当前主题的异常色（已校正可读性）。
QColor ThemeManager::semanticError() const
{
    return readableOnSurface(current().errorColor);
}

/// @brief 当前主题的警告色（已校正可读性）。
QColor ThemeManager::semanticWarning() const
{
    return readableOnSurface(current().warningColor);
}

/// @brief 当前主题的成功色（已校正可读性）。
QColor ThemeManager::semanticSuccess() const
{
    return readableOnSurface(current().successColor);
}

/// @brief 当前主题的提示色（已校正可读性）。
QColor ThemeManager::semanticInfo() const
{
    return readableOnSurface(current().infoColor);
}

/// @brief 当前主题的冲突色（已校正可读性），用于快捷键重复等需要拉开层次的状态。
QColor ThemeManager::semanticConflict() const
{
    return readableOnSurface(current().conflictColor);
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
        MVP_LOG_WARNING(lcTheme) << "主题样式文件缺失：" << theme.qssPath;
        return false;
    }

    const QString styleSheet = ThemeManager::scaledStyleSheet(
        QString::fromUtf8(file.readAll()), AppSettings::uiFontSizePx());
    // 先切 m_currentId，随后补下拉框弹层时 applyComboBoxTheme 才能取到新主题。
    m_currentId = theme.id;
    if (qApp != nullptr) {
        // QSS 只管 QSS 能表达的部分；滚动条箭头、部分原生绘制的控件、
        // 未被选择器命中的容器底仍读 QPalette，过去一直沿用系统浅色调色板，
        // 深色主题下会出现白块，这里按主题重建一份全局调色板。
        qApp->setPalette(buildPalette(theme, listSelectionTextColor()));
        qApp->setStyleSheet(styleSheet);
        // 全局 QSS 对 QComboBoxPrivateContainer 的命中在不同平台不一致；
        // 对已存在的下拉框逐个补写弹层调色板，运行时新建的由 eventFilter 兜底。
        const QList<QWidget *> widgets = QApplication::allWidgets();
        for (QWidget *widget : widgets) {
            if (QComboBox *combo = qobject_cast<QComboBox *>(widget))
                applyComboBoxTheme(combo);
        }
    }

    MVP_LOG_INFO(lcTheme) << "已应用主题：" << theme.id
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

    const ThemeInfo theme = current();
    const bool dark = theme.fadeColor.lightness() < 128;
    const int accentHue = theme.accentColor.hslHue() >= 0
                              ? theme.accentColor.hslHue()
                              : (dark ? 210 : 330);

    // 弹层不写死深紫/白紫，而是从当前主题的 fadeColor + accentColor 推导，
    // 四套内置主题（深冷/深暖/浅冷/浅暖）不会出现“主界面换了、弹层没换”。
    const QColor background = dark ? theme.fadeColor.lighter(112) : theme.fadeColor;
    const QColor text = QColor::fromHslF(accentHue / 360.0,
                                         dark ? 0.38 : 0.24,
                                         dark ? 0.90 : 0.20);
    const QColor border = blendColor(background, theme.accentColor, dark ? 0.38 : 0.30);
    const QColor hover = blendColor(background, theme.accentColor, dark ? 0.10 : 0.07);
    const QColor selected = dark ? theme.accentColor.darker(185)
                                 : blendColor(background, theme.accentColor, 0.20);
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
        .arg(background.name())
        .arg(text.name())
        .arg(rgbaCss(border, dark ? 42 : 32))
        .arg(selected.name())
        .arg(selectedText.name())
        .arg(hover.name()));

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
    const QString saved = AppSettings::themeId();
    const bool ok = apply(saved);
    // 主题被裁撤后（旧的 light、sakura、mint）find() 会回落到首套，
    // 顺手把设置改写成回落后的 id，避免设置页长期显示与实际不一致。
    const QString resolved = find(saved).id;
    if (!resolved.isEmpty() && resolved != saved)
        AppSettings::setThemeId(resolved);
    return ok;
}

/// @brief 给窗口原生标题栏套用当前主题的明暗与配色。
/// @param window 目标窗口；内部按 fadeColor 亮度判断深/浅色。
/// @note 仅在 Windows 生效，其他平台由 WindowChrome 空实现。
void ThemeManager::applyWindowChrome(QWidget *window) const
{
    const ThemeInfo theme = current();
    const bool dark = theme.fadeColor.lightness() < 128;
    const int accentHue = theme.accentColor.hslHue() >= 0
                              ? theme.accentColor.hslHue()
                              : (dark ? 210 : 330);
    // 标题栏文字也从主题强调色推导：深色主题取高明度冷/暖白，浅色主题取低明度同色系深色。
    const QColor text = QColor::fromHslF(accentHue / 360.0,
                                         dark ? 0.22 : 0.18,
                                         dark ? 0.88 : 0.22);
    WindowChrome::apply(window, dark, theme.fadeColor, text);
}
