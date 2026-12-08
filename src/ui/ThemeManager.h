#ifndef THEMEMANAGER_H
#define THEMEMANAGER_H

#include "settings/AppSettings.h"

#include <QColor>
#include <QObject>
#include <QString>
#include <QVector>

/// 外观主题元数据：样式表优先取程序目录 resources/themes 下的用户文件，
/// 缺失时回落到内置 qrc；C++ 只保留自绘控件需要的那几个颜色。
/// QSS 负责能静态描述的一切，自绘（视频圆角、歌词渐隐）从这里取色。
struct ThemeInfo {
    QString id;
    QString name;
    QString qssPath;      ///< ":/themes/dark.qss" 或 exe 目录下的 .qss 绝对路径
    QColor fadeColor;     ///< 歌词面板渐隐用的底色
    QColor accentColor;   ///< 当前歌词行等强调色
    QColor stageBorder;   ///< 视频舞台描边
    /// 音乐动感视图的配色序号（0..3）。主题是唯一入口：界面样式和动感
    /// 视图配色同属一套主题，设置页不再单列一个“舞台配色”下拉。
    int stagePalette = 0;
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

    /// 重新扫描 exe 目录 resources/themes 下的 *.json，刷新可选主题列表。
    /// 打开设置页前调用，用户新放进去的主题无需重启即可出现在下拉框。
    void refreshUserThemes();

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

    /// 内置主题表（QSS 走 qrc，用户目录缺文件时仍能启动）。
    static QVector<ThemeInfo> builtinThemes();
    /// 把 resources/themes 下 *.json 的主题并入 m_themes；
    /// 同 id 的内置主题允许被用户文件覆盖样式与元数据。
    void loadUserThemes();

    QVector<ThemeInfo> m_themes;
    QString m_currentId;
};

#endif // THEMEMANAGER_H
