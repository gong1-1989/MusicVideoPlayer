/// @file SourceParserSettingsDialog.cpp
/// @brief 外部解析器配置窗口的实现：命令、参数模板、超时、探测词典与协议说明。
#include "ui/SourceParserSettingsDialog.h"

#include "ui/ThemeManager.h"
#include "ui_SourceParserSettingsDialog.h"
#include "util/Logging.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QLineEdit>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>

Q_LOGGING_CATEGORY(lcSourceParserSettings, "mvp.ui.sources")

namespace {

/// 词典类型的中文标签：只有“试搜关联词”需要区分音乐/影视，其余两组对两种类型都生效。
QString typeTitle(const QString &type)
{
    if (type == QLatin1String("music"))
        return QCoreApplication::translate("SourceParserSettingsDialog", "音乐");
    if (type == QLatin1String("video"))
        return QCoreApplication::translate("SourceParserSettingsDialog", "影视");
    return QCoreApplication::translate("SourceParserSettingsDialog", "通用");
}

/// 与 ProbeWords 读盘时的归一化保持一致，避免面板里的大小写和实际匹配规则不一致。
void normalizeEntry(ProbeWords::Entry *entry)
{
    entry->text = entry->text.trimmed();
    if (entry->group != ProbeWords::Group::Keyword)
        entry->text = entry->text.toLower();
    if (entry->type.trimmed().isEmpty())
        entry->type = QStringLiteral("any");
    entry->type = entry->type.trimmed().toLower();
}

} // namespace

SourceParserSettingsDialog::SourceParserSettingsDialog(
    const SourceParserSettings &settings, QWidget *parent)
    : QDialog(parent)
    , ui(new Ui::SourceParserSettingsDialog)
{
    MVP_LOG_INFO(lcSourceParserSettings) << "初始化外部解析器配置窗口";
    ui->setupUi(this);
    setModal(true);
    setWindowTitle(tr("外部解析器配置"));

    ui->edit_command->setText(settings.command);
    ui->edit_arguments->setText(settings.arguments);
    ui->spin_timeout->setValue(qBound(5000, settings.timeoutMs, 600000));

    // 卡片用的是统一 settingsCard 样式，显式开启 styled background 才会绘制。
    for (QWidget *card : {static_cast<QWidget *>(ui->card_protocol),
                          static_cast<QWidget *>(ui->card_words)}) {
        card->setAttribute(Qt::WA_StyledBackground, true);
        card->style()->unpolish(card);
        card->style()->polish(card);
    }

    // 词典分组下拉：itemData 存 JSON 里的分组 id，显示用中文标题。
    for (const ProbeWords::Group group : {ProbeWords::Group::Keyword,
                                          ProbeWords::Group::HomeWord,
                                          ProbeWords::Group::KeywordField}) {
        ui->combo_wordGroup->addItem(ProbeWords::groupTitle(group),
                                     ProbeWords::groupId(group));
    }
    ui->combo_wordType->addItem(tr("音乐"), QStringLiteral("music"));
    ui->combo_wordType->addItem(tr("影视"), QStringLiteral("video"));
    ui->combo_wordType->addItem(tr("通用"), QStringLiteral("any"));

    QHeaderView *header = ui->table_words->horizontalHeader();
    header->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    ui->table_words->verticalHeader()->setVisible(false);

    connect(ui->btn_browse, &QPushButton::clicked, this,
            &SourceParserSettingsDialog::browseCommand);
    connect(ui->btn_cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(ui->btn_save, &QPushButton::clicked, this, &QDialog::accept);
    connect(ui->btn_addWord, &QPushButton::clicked, this,
            &SourceParserSettingsDialog::addWord);
    connect(ui->btn_removeWord, &QPushButton::clicked, this,
            &SourceParserSettingsDialog::removeSelectedWord);
    connect(ui->edit_newWord, &QLineEdit::returnPressed, this,
            &SourceParserSettingsDialog::addWord);
    connect(ui->combo_wordGroup, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &SourceParserSettingsDialog::syncAddControls);
    connect(ui->table_words, &QTableWidget::itemChanged, this,
            &SourceParserSettingsDialog::onWordItemChanged);

    syncAddControls();
    reloadWordTable();

    ThemeManager::instance().applyWindowChrome(this);
}

SourceParserSettingsDialog::~SourceParserSettingsDialog()
{
    delete ui;
}

SourceParserSettings SourceParserSettingsDialog::parserSettings() const
{
    SourceParserSettings settings;
    settings.command = ui->edit_command->text().trimmed();
    settings.arguments = ui->edit_arguments->text().trimmed();
    settings.timeoutMs = qBound(5000, ui->spin_timeout->value(), 600000);
    return settings;
}

void SourceParserSettingsDialog::browseCommand()
{
    const QString current = ui->edit_command->text().trimmed();
    const QString appDir = QCoreApplication::applicationDirPath();
    QString startDir = appDir;
    if (!current.isEmpty()) {
        const QFileInfo info(current);
        startDir = info.isRelative() ? appDir : info.absolutePath();
    }
    const QString path = QFileDialog::getOpenFileName(
        this, tr("选择外部解析器"), startDir,
        tr("可执行文件 (*.exe);;所有文件 (*)"));
    if (path.isEmpty())
        return;
    MVP_LOG_INFO(lcSourceParserSettings) << "选择外部解析器命令" << path;
    ui->edit_command->setText(QDir::toNativeSeparators(path));
}

void SourceParserSettingsDialog::reloadWordTable()
{
    m_words = ProbeWords::entries();
    rebuildWordRows();
    MVP_LOG_INFO(lcSourceParserSettings) << "探测词典面板已刷新，共" << m_words.size() << "条";
}

void SourceParserSettingsDialog::rebuildWordRows()
{
    // 只按内存里的 m_words 重画：增删词时不能再去读盘，否则用户尚未保存的
    // 勾选状态会被上次落盘的内容盖回去。
    m_updatingWords = true;
    ui->table_words->setRowCount(m_words.size());
    for (int row = 0; row < m_words.size(); ++row) {
        const ProbeWords::Entry &entry = m_words.at(row);

        QTableWidgetItem *check = new QTableWidgetItem;
        check->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        check->setCheckState(entry.enabled ? Qt::Checked : Qt::Unchecked);
        ui->table_words->setItem(row, 0, check);

        // 词条与词典列一律只读：内置词不允许改，用户词要改就删掉重加，
        // 避免出现“面板里改了一个字、文件里却是另一个词”的错位。
        QTableWidgetItem *text = new QTableWidgetItem(entry.text);
        text->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        ui->table_words->setItem(row, 1, text);

        QTableWidgetItem *group = new QTableWidgetItem(ProbeWords::groupTitle(entry.group));
        group->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        ui->table_words->setItem(row, 2, group);

        QTableWidgetItem *type =
            new QTableWidgetItem(entry.group == ProbeWords::Group::Keyword
                                     ? typeTitle(entry.type)
                                     : QStringLiteral("-"));
        type->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        ui->table_words->setItem(row, 3, type);

        QTableWidgetItem *origin =
            new QTableWidgetItem(entry.builtin ? tr("内置") : tr("自定义"));
        origin->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        ui->table_words->setItem(row, 4, origin);
    }
    m_updatingWords = false;
}

void SourceParserSettingsDialog::syncAddControls()
{
    // 只有“试搜关联词”分音乐/影视，另外两组对两种类型都生效，隐藏类型下拉。
    const QString groupId = ui->combo_wordGroup->currentData().toString();
    ui->combo_wordType->setEnabled(groupId == ProbeWords::groupId(ProbeWords::Group::Keyword));
}

void SourceParserSettingsDialog::addWord()
{
    const QString text = ui->edit_newWord->text().trimmed();
    if (text.isEmpty())
        return;

    ProbeWords::Group group = ProbeWords::Group::Keyword;
    ProbeWords::groupFromId(ui->combo_wordGroup->currentData().toString(), &group);

    ProbeWords::Entry entry;
    entry.group = group;
    entry.text = text;
    entry.type = group == ProbeWords::Group::Keyword
                     ? ui->combo_wordType->currentData().toString()
                     : QStringLiteral("any");
    entry.builtin = false;
    entry.enabled = true;
    normalizeEntry(&entry);

    for (const ProbeWords::Entry &existing : m_words) {
        if (existing.key() == entry.key()) {
            QMessageBox::information(
                this, tr("词条已存在"),
                tr("“%1”已经在“%2”里了，不需要重复添加。")
                    .arg(entry.text, ProbeWords::groupTitle(group)));
            return;
        }
    }

    m_words.append(entry);
    MVP_LOG_INFO(lcSourceParserSettings) << "新增探测词" << entry.text
                                         << ProbeWords::groupTitle(group);
    rebuildWordRows();
    ui->edit_newWord->clear();
    ui->edit_newWord->setFocus();
    const int row = m_words.size() - 1;
    if (row >= 0) {
        ui->table_words->selectRow(row);
        ui->table_words->scrollToItem(ui->table_words->item(row, 1));
    }
}

void SourceParserSettingsDialog::removeSelectedWord()
{
    const int row = ui->table_words->currentRow();
    if (row < 0 || row >= m_words.size())
        return;
    if (m_words.at(row).builtin) {
        QMessageBox::information(
            this, tr("内置词不可删除"),
            tr("内置词随程序发布，只能取消勾选来临时停用。"));
        return;
    }
    MVP_LOG_INFO(lcSourceParserSettings) << "删除自定义探测词" << m_words.at(row).text;
    m_words.removeAt(row);
    rebuildWordRows();
}

void SourceParserSettingsDialog::onWordItemChanged(QTableWidgetItem *item)
{
    if (m_updatingWords || item == nullptr || item->column() != 0)
        return;
    const int row = item->row();
    if (row < 0 || row >= m_words.size())
        return;
    m_words[row].enabled = item->checkState() == Qt::Checked;
}

bool SourceParserSettingsDialog::saveWords()
{
    QString error;
    if (!ProbeWords::saveUserConfig(m_words, &error)) {
        MVP_LOG_WARNING(lcSourceParserSettings) << "探测词典保存失败" << error;
        QMessageBox::warning(this, tr("词典保存失败"),
                             error.isEmpty() ? tr("无法写入用户词库文件。") : error);
        return false;
    }
    return true;
}

void SourceParserSettingsDialog::accept()
{
    if (ui->edit_command->text().trimmed().isEmpty()) {
        MVP_LOG_WARNING(lcSourceParserSettings) << "外部解析器命令为空，拒绝保存";
        QMessageBox::warning(this, tr("缺少解析器"),
                             tr("请先填写外部解析器命令，或选择可执行文件。"));
        return;
    }
    if (!saveWords())
        return;
    MVP_LOG_INFO(lcSourceParserSettings) << "保存外部解析器配置"
                                         << ui->edit_command->text().trimmed()
                                         << ui->spin_timeout->value();
    QDialog::accept();
}
