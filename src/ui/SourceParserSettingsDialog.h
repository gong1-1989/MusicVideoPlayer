#ifndef SOURCEPARSERSETTINGSDIALOG_H
#define SOURCEPARSERSETTINGSDIALOG_H

#include "net/ProbeWords.h"
#include "ui/SourceProbeDialog.h"

#include <QDialog>
#include <QPoint>
#include <QVector>

class QLabel;
class QLineEdit;
class QSpinBox;
class QTableWidget;
class QTableWidgetItem;

QT_BEGIN_NAMESPACE
namespace Ui {
class SourceParserSettingsDialog;
}
QT_END_NAMESPACE

/// 外部解析器配置窗口：命令、参数模板、单站点超时，以及三张探测词典卡片。
///
/// 探测词典（试搜关联词 / 音乐站特征词 / 搜索参数名）以前写死在 SourceProbe 里，
/// 这里改成每张词典一张卡片：内置词只读，只能右键启用/禁用；自定义词可右键
/// 添加、重命名、删除，落在 Data/probe-words.json，点“确定”即写入并立即生效。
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
    /// 点“启用”列：同一处收口原生勾选与“只选中不翻转”两种情况，并刷新卡片计数。
    void onWordCellClicked(int row, int column);

private:
    void buildWordCards();
    void refreshWordTables();
    void refreshWordTable(ProbeWords::Group group);
    /// 按“表单高度 + 三张卡片总高 + 按钮”算窗口该多大，再被屏幕可用区域截断。
    void adjustDialogSize();
    int wordCardsNaturalHeight() const;
    void showWordMenu(QTableWidget *table, ProbeWords::Group group, const QPoint &pos);
    void addWord(ProbeWords::Group group, const QString &type);
    void renameWord(const QString &key);
    void removeWord(const QString &key);
    void toggleWord(const QString &key);
    int indexOfKey(const QString &key) const;
    bool saveWords();

    Ui::SourceParserSettingsDialog *ui;
    QVector<ProbeWords::Entry> m_words;
    /// 刷新表格期间要挡住 itemChanged，否则程序回填的勾选状态会被当成用户操作。
    bool m_updatingWords = false;
    /// 按 ProbeWords::Group 的枚举值索引：Keyword=0、HomeWord=1、KeywordField=2。
    QTableWidget *m_wordTable[3] = {nullptr, nullptr, nullptr};
    QLabel *m_wordTitle[3] = {nullptr, nullptr, nullptr};
    /// 首次打开按内容定尺寸；之后增删词只允许把窗口撑大，不抢用户手动拉过的尺寸。
    bool m_sizeAdjusted = false;
};

#endif // SOURCEPARSERSETTINGSDIALOG_H
