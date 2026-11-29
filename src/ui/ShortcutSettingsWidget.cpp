/// @file ShortcutSettingsWidget.cpp
/// @brief 可嵌入设置页的快捷键草稿编辑控件实现。
#include "ui/ShortcutSettingsWidget.h"

#include "settings/AppShortcuts.h"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QToolButton>
#include <QVBoxLayout>

/// @brief 构建快捷键编辑表格。
/// @param bindings 当前草稿；会与 AppSettings 中的值合并，传入草稿优先。
ShortcutSettingsWidget::ShortcutSettingsWidget(const QHash<QString, QString> &bindings,
                                               QWidget *parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("ShortcutSettingsWidget"));

    m_defaults = AppShortcuts::defaultBindings();
    m_bindings = AppShortcuts::currentBindings();
    for (auto it = bindings.cbegin(); it != bindings.cend(); ++it)
        m_bindings.insert(it.key(), AppShortcuts::normalizeSequence(it.value()));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto *title = new QLabel(tr("自定义快捷键"), this);
    title->setObjectName(QStringLiteral("label_sectionTitle"));
    root->addWidget(title);

    auto *intro = new QLabel(
        tr("点击“快捷键”单元格后直接按下新的组合键；留空表示不绑定。"
           "播放 / 暂停、全屏 / 退出全屏是切换动作，只占一个快捷键。"),
        this);
    intro->setObjectName(QStringLiteral("label_hint"));
    intro->setWordWrap(true);
    root->addWidget(intro);

    m_table = new QTableWidget(this);
    m_table->setObjectName(QStringLiteral("table_shortcuts"));
    m_table->setColumnCount(4);
    m_table->setHorizontalHeaderLabels(
        QStringList{tr("动作"), tr("快捷键"), tr("缺省值"), tr("操作")});
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setShowGrid(false);
    m_table->setAlternatingRowColors(false);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    m_table->setColumnWidth(1, 250);
    m_table->setColumnWidth(2, 110);
    m_table->setColumnWidth(3, 100);
    // 嵌入滚动页后表格没有整窗高度可撑，给一个舒适下限，超出时表格内部滚动。
    m_table->setMinimumHeight(360);
    root->addWidget(m_table, 1);

    m_hint = new QLabel(this);
    m_hint->setObjectName(QStringLiteral("label_hint"));
    m_hint->setWordWrap(true);
    root->addWidget(m_hint);

    auto *buttons = new QHBoxLayout;
    auto *defaultsButton = new QPushButton(tr("全部恢复缺省值"), this);
    buttons->addWidget(defaultsButton);
    buttons->addStretch(1);
    root->addLayout(buttons);

    connect(defaultsButton, &QPushButton::clicked, this,
            &ShortcutSettingsWidget::resetAllToDefaults);

    buildRows();
    refreshConflictHint();
}

QHash<QString, QString> ShortcutSettingsWidget::bindings() const
{
    return collectBindings();
}

/// @brief 按全局动作表创建每一行：动作名、快捷键编辑器、缺省值和恢复按钮。
/// @note 编辑器只允许一个组合键；空快捷键表示该动作不绑定，不做默认回落。
void ShortcutSettingsWidget::buildRows()
{
    const QVector<AppShortcuts::Action> &actions = AppShortcuts::actions();
    m_table->setRowCount(actions.size());

    for (int row = 0; row < actions.size(); ++row) {
        const AppShortcuts::Action &action = actions.at(row);
        m_table->setRowHeight(row, 42);

        auto *label = new QTableWidgetItem(action.label);
        if (action.toggle) {
            label->setToolTip(tr("强对立动作合并为一个切换动作，只绑定一个快捷键。"));
        }
        m_table->setItem(row, 0, label);

        auto *edit = new QKeySequenceEdit(m_table);
        edit->setMaximumSequenceLength(1);
        edit->setKeySequence(
            QKeySequence::fromString(m_bindings.value(action.id),
                                     QKeySequence::PortableText));
        auto *clearButton = new QToolButton(m_table);
        clearButton->setText(tr("清除"));
        clearButton->setToolTip(tr("取消这个动作的快捷键。"));
        connect(clearButton, &QToolButton::clicked, edit, &QKeySequenceEdit::clear);
        connect(edit, &QKeySequenceEdit::keySequenceChanged, this,
                [this](const QKeySequence &) { refreshConflictHint(); });

        auto *editCell = new QWidget(m_table);
        auto *editLayout = new QHBoxLayout(editCell);
        editLayout->setContentsMargins(4, 3, 4, 3);
        editLayout->setSpacing(4);
        editLayout->addWidget(edit, 1);
        editLayout->addWidget(clearButton);
        m_table->setCellWidget(row, 1, editCell);
        m_editors.insert(action.id, edit);

        const QString defaultText = m_defaults.value(action.id);
        auto *defaultItem = new QTableWidgetItem(
            defaultText.isEmpty() ? tr("未设置") : defaultText);
        defaultItem->setTextAlignment(Qt::AlignCenter);
        m_table->setItem(row, 2, defaultItem);

        auto *resetButton = new QToolButton(m_table);
        resetButton->setText(tr("恢复"));
        resetButton->setToolTip(tr("把这个动作恢复成缺省快捷键：%1").arg(defaultText));
        connect(resetButton, &QToolButton::clicked, this, [this, action] {
            if (QKeySequenceEdit *edit = m_editors.value(action.id)) {
                edit->setKeySequence(
                    QKeySequence::fromString(m_defaults.value(action.id),
                                             QKeySequence::PortableText));
            }
        });
        auto *resetCell = new QWidget(m_table);
        auto *resetLayout = new QHBoxLayout(resetCell);
        resetLayout->setContentsMargins(4, 3, 4, 3);
        resetLayout->addWidget(resetButton);
        m_table->setCellWidget(row, 3, resetCell);
    }
}

/// @brief 把所有动作恢复为缺省快捷键，并立即刷新冲突提示。
/// @note 只改界面草稿，用户点主设置页“保存”后才会真正落盘。
void ShortcutSettingsWidget::resetAllToDefaults()
{
    for (const AppShortcuts::Action &action : AppShortcuts::actions()) {
        if (QKeySequenceEdit *edit = m_editors.value(action.id)) {
            edit->setKeySequence(
                QKeySequence::fromString(m_defaults.value(action.id),
                                         QKeySequence::PortableText));
        }
    }
    refreshConflictHint();
}

/// @brief 从表格收集当前草稿。
/// @return 动作 id 到规范化快捷键的映射；空编辑器对应空字符串。
QHash<QString, QString> ShortcutSettingsWidget::collectBindings() const
{
    QHash<QString, QString> bindings;
    for (const AppShortcuts::Action &action : AppShortcuts::actions()) {
        QKeySequenceEdit *edit = m_editors.value(action.id);
        const QString sequence = edit != nullptr
                                     ? AppShortcuts::normalizeSequence(
                                           edit->keySequence().toString(QKeySequence::PortableText))
                                     : QString();
        bindings.insert(action.id, sequence);
    }
    return bindings;
}

/// @brief 保存前校验快捷键是否重复。
/// @return 无冲突返回 true；有冲突时弹出中文说明并返回 false。
bool ShortcutSettingsWidget::validateAndWarn(QWidget *dialogParent)
{
    const QHash<QString, QString> bindings = collectBindings();
    const QVector<AppShortcuts::Conflict> duplicate =
        AppShortcuts::conflicts(bindings);
    if (duplicate.isEmpty())
        return true;

    QMessageBox::warning(
        dialogParent != nullptr ? dialogParent : this, tr("快捷键重复"),
        tr("同一个快捷键只能绑定一个动作。请先改掉下面这些重复项：\n\n%1\n\n"
           "播放 / 暂停、全屏 / 退出全屏已经是切换动作，不需要再分别绑定“播放”和“暂停”。")
            .arg(AppShortcuts::conflictMessage(duplicate)));
    return false;
}

/// @brief 实时刷新表格下方的重复提示。
/// @note 冲突只做提示，不阻止继续编辑；真正拦截发生在主设置页保存。
void ShortcutSettingsWidget::refreshConflictHint()
{
    if (m_hint == nullptr)
        return;
    const QVector<AppShortcuts::Conflict> duplicate =
        AppShortcuts::conflicts(collectBindings());
    if (duplicate.isEmpty()) {
        m_hint->setText(tr("快捷键无重复；留空表示不绑定。"));
        m_hint->setStyleSheet(QString());
    } else {
        m_hint->setText(tr("快捷键重复：%1").arg(
            AppShortcuts::conflictMessage(duplicate).replace(QLatin1Char('\n'),
                                                             QStringLiteral("；"))));
        m_hint->setStyleSheet(QStringLiteral("color:#ff6b92;"));
    }
}
