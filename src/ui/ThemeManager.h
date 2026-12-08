#ifndef THEMEMANAGER_H
#define THEMEMANAGER_H

#include "settings/AppSettings.h"

#include <QColor>
#include <QObject>
#include <QString>
#include <QVector>

/// 外观主题元数据：QSS 全部内置在 qrc，运行时不读取任何外部主题文件；
/// C++ 只保留自绘控件需要的那几个颜色。
/// QSS 负责能静态描述的一切，自绘（视频圆角、歌词渐隐）从这里取色。
struct ThemeInfo {
    QString id;
    QString name;
    QString qssPath;      ///< 固定为 ":/themes/<id>.qss"
    QColor fadeColor;     ///< 歌词面板渐隐用的底色
    QColor accentColor;   ///< 当前歌词行等强调色
    QColor stageBorder;   ///< 视频舞台描边
    /// 音乐动感视图的配色序号（0..3）。主题是唯一入口：界面样式和动感
    /// 视图配色同属一套主题，设置页不再单列一个“舞台配色”下拉。
    int stagePalette = 0;
    /// 全局文字色：与各主题 QSS 的 QWidget 文本色一致，用于 QPalette。
    QColor textColor;
    /// 面板/输入框底色：QPalette Window/Base/Button 的派生基准。
    QColor panelColor;
    /// 语义色（异常/警告/成功/提示/冲突）。过去在对话框里写死十六进制，
    /// 只有亮度被校正、色相固定在 One Dark 调色板，四套主题下不成套；
    /// 现在每套主题各有一组，界面统一从 ThemeManager 取。
    QColor errorColor;
    QColor warningColor;
    QColor successColor;
    QColor infoColor;
    QColor conflictColor;
};

class QComboBox;
class QWidget;

class ThemeManager : public QObject
{
    Q_OBJECT

public:
    static ThemeManager &instance();
    ~ThemeManager() override;

    const QVector<ThemeInfo> &themes() const { return m_themes; }
    ThemeInfo current() const;

    /// 加载并应用主题；失败时返回 false（保留当前样式）
    bool apply(const QString &id);
    /// 按设置里的主题应用
    bool applySaved();

    /// 把主题 QSS 中所有 font-size: Npx 按基础字号相对 13px 的差值统一调整。
    /// QSS 会覆盖 QApplication 的字体设置，因此字号必须在这里改，不能只改应用字体。
    static QString scaledStyleSheet(const QString &qss, int basePx);

    /// 列表选中行的可读文字色。QSS 的 ::item:selected color 只作用于基类
    /// 委托绘制，跑马灯委托自行 drawText 时必须按当前主题底色重新选色，
    /// 否则浅色主题会继续使用 QPalette::HighlightedText 的白色，选中文字不可见。
    QColor listSelectionTextColor() const;

    /// 把固定语义色（成功/警告/错误/提示）调整为当前底色上可读的亮度。
    /// 状态色过去在对话框里写死十六进制，浅色主题下会因亮度不合适而发灰或刺眼；
    /// 这里只改 HSL 的亮度、保留色相与饱和度，深底提亮、浅底压暗。
    QColor readableOnSurface(const QColor &base) const;

    /// 当前主题的语义色（已按底色校正可读性）：异常、警告、成功、提示、冲突。
    /// @note 界面不要再直接写 `#e06c75` 之类的十六进制；新增状态色时先加进
    ///       ThemeInfo，由四套主题各自给值，否则浅色主题会沿用深色调。
    QColor semanticError() const;
    QColor semanticWarning() const;
    QColor semanticSuccess() const;
    QColor semanticInfo() const;
    QColor semanticConflict() const;

    /// 按主题给 QComboBox 弹层直接写入调色板/局部样式。
    /// QSS 的 QComboBox QAbstractItemView 在部分平台上命不中弹层，弹层会回落到
    /// Fusion 的白色窗口底；这里绕过选择器匹配，保证弹层底色和条目文字可控。
    void applyComboBoxTheme(QComboBox *combo) const;

    /// 按当前主题给窗口原生标题栏上色（Windows 生效，其它平台空实现）
    void applyWindowChrome(QWidget *window) const;

signals:
    void themeChanged(const ThemeInfo &theme);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    ThemeManager();
    ThemeInfo find(const QString &id) const;

    /// 内置主题表（QSS 走 qrc，与外部文件无关）。
    static QVector<ThemeInfo> builtinThemes();

    QVector<ThemeInfo> m_themes;
    QString m_currentId;
};

#endif // THEMEMANAGER_H
