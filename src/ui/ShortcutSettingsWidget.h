#ifndef SHORTCUTSETTINGSWIDGET_H
#define SHORTCUTSETTINGSWIDGET_H

#include <QHash>
#include <QString>
#include <QWidget>

class QLabel;
class QKeySequenceEdit;
class QTableWidget;

/// 可嵌入系统设置页的快捷键编辑器。只维护草稿，不写 AppSettings；
/// 由 SettingsDialog 在“保存”时统一校验并提交，取消则整体丢弃。
class ShortcutSettingsWidget : public QWidget
{
    Q_OBJECT

public:
    explicit ShortcutSettingsWidget(const QHash<QString, QString> &bindings,
                                    QWidget *parent = nullptr);

    /// 当前界面草稿：动作 id 到规范化快捷键的映射。
    QHash<QString, QString> bindings() const;

    /// 保存前校验重复；有冲突时弹出说明并返回 false。
    bool validateAndWarn(QWidget *dialogParent);

private:
    void buildRows();
    void resetAllToDefaults();
    QHash<QString, QString> collectBindings() const;
    void refreshConflictHint();

    QTableWidget *m_table = nullptr;
    QLabel *m_hint = nullptr;
    QHash<QString, QKeySequenceEdit *> m_editors;
    QHash<QString, QString> m_bindings;
    QHash<QString, QString> m_defaults;
};

#endif // SHORTCUTSETTINGSWIDGET_H
