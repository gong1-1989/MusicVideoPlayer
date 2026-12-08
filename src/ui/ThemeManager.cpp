/// @file ThemeManager.cpp
/// @brief 主题元数据、QSS 加载与字号缩放实现。
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include "ui/WindowChrome.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLoggingCategory>
#include <QPalette>
#include <QRegularExpression>
#include <QWidget>

Q_LOGGING_CATEGORY(lcTheme, "mvp.ui.theme")

namespace {

/// @brief 用户主题目录：exe 目录/resources/themes。
/// @note 发布包会随附 dark.json/light.json 与对应 QSS；用户可直接改这两个 QSS，
///       或复制一份改 id 后放进同目录，重启/重开设置页即出现新主题。
QDir userThemeDir()
{
    return QDir(QDir(QCoreApplication::applicationDirPath())
                    .filePath(QStringLiteral("resources/themes")));
}

/// @brief 主题 id 只允许字母数字与下划线/连字符，避免被拼成异常路径。
bool isValidThemeId(const QString &id)
{
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_-]{0,31}$"));
    return pattern.match(id).hasMatch();
}

/// @brief 读取 JSON 颜色字段；非法或缺省时回退到给定颜色。
QColor jsonColor(const QJsonObject &object, const QString &key, const QColor &fallback)
{
    const QString text = object.value(key).toString().trimmed();
    if (text.isEmpty())
        return fallback;
    const QColor color(text);
    return color.isValid() ? color : fallback;
}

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
ThemeManager::ThemeManager()
{
    m_themes = builtinThemes();
    m_currentId = m_themes.isEmpty() ? QString() : m_themes.first().id;

    // 启动时先并入用户主题：resources/themes 下的 JSON 既是说明文件，
    // 也是用户覆盖内置样式的入口。
    loadUserThemes();

    // 弹层的 QComboBoxPrivateContainer 是运行时才创建的独立顶层窗口；
    // 在 Polish/Show 时补一次调色板，能覆盖启动后才创建的下拉框。
    if (qApp != nullptr)
        qApp->installEventFilter(this);
}

/// @brief 内置主题基线：QSS 全在 qrc 里，保证用户目录被删空也能正常启动。
QVector<ThemeInfo> ThemeManager::builtinThemes()
{
    // 四套深色“舞台”主题共用 dark.qss：差异只在强调色和动感视图配色，
    // 这样主题下拉里选一套就等于界面 + 动感视图一起换，不需要第二个入口。
    // fadeColor 与 dark 保持一致：QSS 静态底色写死在 dark.qss 里，改底色会让
    // 歌词面板渐隐和样式表画面出现接缝。
    return {
        {QStringLiteral("dark"), QStringLiteral("夜潮青紫"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26),
         QColor(0x6f, 0xe6, 0xff), QColor(120, 170, 235, 60), 0},
        {QStringLiteral("sakura"), QStringLiteral("夜樱粉霓"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26),
         QColor(0xff, 0x96, 0xdc), QColor(255, 150, 220, 60), 1},
        {QStringLiteral("mint"), QStringLiteral("深海薄荷"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26),
         QColor(0x5c, 0xf0, 0xd6), QColor(92, 240, 214, 60), 2},
        {QStringLiteral("amber"), QStringLiteral("暮金琥珀"),
         QStringLiteral(":/themes/dark.qss"), QColor(0x10, 0x12, 0x26),
         QColor(0xff, 0xce, 0x8c), QColor(255, 206, 140, 60), 3},
        {QStringLiteral("blue"), QStringLiteral("蓝色梦幻"),
         QStringLiteral(":/themes/blue.qss"), QColor(0xe8, 0xf7, 0xff),
         QColor(0x21, 0x78, 0xac), QColor(33, 120, 172, 70), 0},
        {QStringLiteral("light"), QStringLiteral("轻快明亮梦幻"),
         QStringLiteral(":/themes/light.qss"), QColor(0xfd, 0xfc, 0xff),
         QColor(0x6a, 0x4b, 0xff), QColor(120, 130, 220, 70), 0},
        {QStringLiteral("pink"), QStringLiteral("粉色梦幻"),
         QStringLiteral(":/themes/pink.qss"), QColor(0xff, 0xf6, 0xfa),
         QColor(0xe8, 0x5f, 0xae), QColor(232, 95, 174, 70), 0},
    };
}

/// @brief 扫描 resources/themes/*.json，把用户主题并入主题表。
/// @note 规则：
///       1) id 必须是字母数字/下划线/连字符，文件名不限；
///       2) qss 缺省为 "<id>.qss"，相对 JSON 所在目录解析，禁止绝对路径与 ..
///       3) 同 id 覆盖内置主题的显示名与颜色；QSS 文件存在时连样式一起覆盖，
///          不存在则保留内置 qrc，避免删掉一个文件就打不开界面；
///       4) 新增 id 必须有真实 QSS 文件才收录，坏配置只写日志不阻断启动。
void ThemeManager::loadUserThemes()
{
    const QDir dir = userThemeDir();
    if (!dir.exists())
        return;

    const QFileInfoList files = dir.entryInfoList({QStringLiteral("*.json")},
                                                 QDir::Files, QDir::Name);
    for (const QFileInfo &info : files) {
        QFile file(info.absoluteFilePath());
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            MVP_LOG_WARNING(lcTheme) << "无法读取主题配置：" << info.absoluteFilePath();
            continue;
        }

        QJsonParseError error{};
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject()) {
            MVP_LOG_WARNING(lcTheme) << "主题配置不是合法 JSON：" << info.fileName();
            continue;
        }

        const QJsonObject object = doc.object();
        const QString id = object.value(QStringLiteral("id")).toString().trimmed();
        if (!isValidThemeId(id)) {
            MVP_LOG_WARNING(lcTheme) << "主题 id 非法（仅允许字母数字/下划线/连字符）："
                               << info.fileName() << id;
            continue;
        }

        QString qssName = object.value(QStringLiteral("qss")).toString().trimmed();
        if (qssName.isEmpty())
            qssName = id + QStringLiteral(".qss");
        // 只接受 JSON 同目录下的相对文件名，避免配置把样式指到任意系统路径。
        if (QFileInfo(qssName).isAbsolute() || qssName.contains(QStringLiteral(".."))) {
            MVP_LOG_WARNING(lcTheme) << "主题 QSS 必须是同目录相对路径：" << info.fileName();
            continue;
        }
        const QString qssPath = dir.filePath(qssName);
        const bool qssExists = QFileInfo::exists(qssPath);

        QString name = object.value(QStringLiteral("name")).toString().trimmed();
        if (name.isEmpty())
            name = id;

        // 缺色时沿用内置 dark 的配色，保证自绘控件不会拿到无效颜色。
        const QColor fade = jsonColor(object, QStringLiteral("fadeColor"),
                                      QColor(0x10, 0x12, 0x26));
        const QColor accent = jsonColor(object, QStringLiteral("accentColor"),
                                        QColor(0x6f, 0xe6, 0xff));
        const QColor border = jsonColor(object, QStringLiteral("stageBorder"),
                                        QColor(120, 170, 235, 60));
        // 动感视图配色允许主题配置自带；缺省沿用内置 dark 的 0 号色表。
        const int stagePalette = object.value(QStringLiteral("stagePalette")).toInt(0);

        bool replaced = false;
        for (ThemeInfo &theme : m_themes) {
            if (theme.id != id)
                continue;
            theme.name = name;
            theme.fadeColor = fade;
            theme.accentColor = accent;
            theme.stageBorder = border;
            theme.stagePalette = stagePalette;
            if (qssExists)
                theme.qssPath = qssPath;
            replaced = true;
            break;
        }
        if (replaced)
            continue;

        if (!qssExists) {
            MVP_LOG_WARNING(lcTheme) << "主题缺少 QSS 文件，已跳过：" << info.fileName() << qssName;
            continue;
        }
        m_themes.append({id, name, qssPath, fade, accent, border, stagePalette});
        MVP_LOG_INFO(lcTheme) << "已加载用户主题：" << id << name << qssPath;
    }
}

/// @brief 重新扫描用户主题目录，保留当前主题 id。
/// @note 打开设置页时调用；删除主题文件后当前 id 失效，由 find() 回落到首个内置主题。
void ThemeManager::refreshUserThemes()
{
    m_themes = builtinThemes();
    loadUserThemes();
    // 当前 id 不做强制存在性校验：apply() 找不到样式文件时会保留旧样式。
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

    // 弹层不再写死深紫/白紫，而是从当前主题的 fadeColor + accentColor 推导，
    // 这样蓝色梦幻、粉色梦幻以及用户自定义主题都不会出现“主界面换了、弹层没换”。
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
    return apply(AppSettings::themeId());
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
