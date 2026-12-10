#ifndef SOURCEPARSERSETTINGSDIALOG_H
#define SOURCEPARSERSETTINGSDIALOG_H

#include "net/ProbeWords.h"
#include "ui/SourceProbeDialog.h"

#include <QDialog>
#include <QVector>

class QLabel;
class QLineEdit;
class QSpinBox;
class QTableWidgetItem;

QT_BEGIN_NAMESPACE
namespace Ui {
class SourceParserSettingsDialog;
}
QT_END_NAMESPACE

/// 外部解析器配置窗口：命令、参数模板、单站点超时、探测词典，以及协议说明。
///
/// 探测词典（试搜关联词 / 音乐站特征词 / 搜索参数名）以前写死在 SourceProbe 里，
/// 这里改成可视化维护：内置词只读（只能勾选启用/禁用），用户新增的词落到
/// Data/probe-words.json，点“确定”即写入并立即生效。
class SourceParserSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SourceParserSettingsDialog(const SourceParserSettings &settings,
                                        QWidget *parent = nullptr);
    ~SourceParserSettingsDialog() override;

    SourceParserSettings parserSettings() const;

protected:
    void accept() override;

private slots:
    void browseCommand();
    void addWord();
    void removeSelectedWord();
    void syncAddControls();
    void onWordItemChanged(QTableWidgetItem *item);

private:
    void reloadWordTable();
    void rebuildWordRows();
    bool saveWords();

    Ui::SourceParserSettingsDialog *ui;
    QVector<ProbeWords::Entry> m_words;
    /// 刷新表格期间要挡住 itemChanged，否则程序回填的勾选状态会被当成用户操作。
    bool m_updatingWords = false;
};

#endif // SOURCEPARSERSETTINGSDIALOG_H
