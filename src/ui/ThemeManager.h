#ifndef THEMEMANAGER_H
#define THEMEMANAGER_H

#include "settings/AppSettings.h"

#include <QColor>
#include <QObject>
#include <QString>
#include <QVector>

/// 外观主题元数据：样式表在资源里，C++ 只保留自绘控件需要的那几个颜色。
/// QSS 负责能静态描述的一切，自绘（视频圆角、歌词渐隐）从这里取色。
struct ThemeInfo {
    QString id;
    QString name;
    QString qssPath;      ///< 形如 ":/themes/dark.qss"
    QColor fadeColor;     ///< 歌词面板渐隐用的底色
    QColor accentColor;   ///< 当前歌词行等强调色
    QColor stageBorder;   ///< 视频舞台描边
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

    QVector<ThemeInfo> m_themes;
    QString m_currentId;
};

#endif // THEMEMANAGER_H
