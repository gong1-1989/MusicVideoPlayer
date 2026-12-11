/// @file SourceParserSettingsDialog.cpp
/// @brief 外部解析器配置窗口的实现：命令、参数模板、超时，以及三张探测词典卡片。
#include "ui/SourceParserSettingsDialog.h"

#include "ui/ThemeManager.h"
#include "ui_SourceParserSettingsDialog.h"
#include "util/Logging.h"

#include <QAction>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGuiApplication>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLoggingCategory>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QScreen>
#include <QSpinBox>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcSourceParserSettings, "mvp.ui.sources")

namespace {

/// 词条列：取值放在这里，右键菜单靠它反查 m_words 里的下标。
constexpr int kColumnText = 1;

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

/// 刷新后把用户刚操作过的那条词条选中，省得他在表里再找一遍。
void selectRowForKey(QTableWidget *table, const QString &key)
{
    for (int row = 0; row < table->rowCount(); ++row) {
        const QTableWidgetItem *item = table->item(row, kColumnText);
        if (item != nullptr && item->data(Qt::UserRole).toString() == key) {
            table->selectRow(row);
            table->scrollToItem(item);
            return;
        }
    }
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

    connect(ui->btn_browse, &QPushButton::clicked, this,
            &SourceParserSettingsDialog::browseCommand);
    connect(ui->btn_cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(ui->btn_save, &QPushButton::clicked, this, &QDialog::accept);

    buildWordCards();
    refreshWordTables();
    adjustDialogSize();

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

void SourceParserSettingsDialog::buildWordCards()
{
    // 一张卡片管一张词典：五张词典管的是五件不同的事（拿什么词去试搜、怎么认出
    // 一个音乐站、哪些参数名算搜索框、怎么认出影视站、影视站的路径痕迹），
    // 混在一张表里既难读也难解释，所以拆开。
    struct CardSpec
    {
        ProbeWords::Group group;
        QString hint;
        bool typed; ///< 只有试搜关联词分音乐/影视，需要多一列“类型”
    };

    const QVector<CardSpec> specs = {
        {ProbeWords::Group::Keyword,
         tr("探测网页型音乐源时，真的拿这个词去站内搜一次；搜不出结果才换下一个。"
            "建议至少留一个启用的词，否则试搜这一步无从下手。"),
         true},
        {ProbeWords::Group::HomeWord,
         tr("先打开首页看正文：命中任意一个词就按“能听歌的站”去猜搜索入口。"
            "词越多越容易命中，但误判也会跟着变多。"),
         false},
        {ProbeWords::Group::KeywordField,
         tr("首页表单或接口参数里出现这些名字，才认它是搜索框。"
            "作用是把翻页、分类、登录这些长得像搜索的表单排除掉。"),
         false},
        {ProbeWords::Group::VideoHomeWord,
         tr("影视站的自我介绍：首页正文里出现一个（如 maccms、苹果cms）就按影视站处理，"
            "接下来只试影视接口。"),
         false},
        {ProbeWords::Group::VideoPathWord,
         tr("影视站的路由痕迹：正文或网址里出现一个（如 /index.php/vod/、vodsearch）"
            "就认作影视站。这些路径别的站很少用，比看站名可靠。"),
         false},
    };

    for (const CardSpec &spec : specs) {
        const int slot = static_cast<int>(spec.group);

        QFrame *card = new QFrame(ui->words_container);
        card->setObjectName(QStringLiteral("settingsCard"));
        card->setFrameShape(QFrame::NoFrame);
        // 卡片用的是统一 settingsCard 样式，显式开启 styled background 才会绘制。
        card->setAttribute(Qt::WA_StyledBackground, true);
        card->style()->unpolish(card);
        card->style()->polish(card);

        QVBoxLayout *cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(16, 10, 16, 10);
        cardLayout->setSpacing(6);

        QLabel *title = new QLabel(card);
        title->setObjectName(QStringLiteral("label_sectionTitle"));
        title->setText(ProbeWords::groupTitle(spec.group));
        cardLayout->addWidget(title);
        m_wordTitle[slot] = title;

        QLabel *hint = new QLabel(card);
        hint->setObjectName(QStringLiteral("label_hint"));
        hint->setWordWrap(true);
        hint->setTextFormat(Qt::PlainText);
        hint->setText(spec.hint);
        cardLayout->addWidget(hint);

        QTableWidget *table = new QTableWidget(card);
        table->setColumnCount(spec.typed ? 4 : 3);
        QStringList headers;
        headers << tr("启用") << tr("词条");
        if (spec.typed)
            headers << tr("类型");
        headers << tr("来源");
        table->setHorizontalHeaderLabels(headers);

        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        // 词条一律不可就地编辑：内置词不允许改，自定义词走右键重命名/删除，
        // 免得屏幕上改了一个字、盘里还是旧词。
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setShowGrid(false);
        table->setWordWrap(false);
        table->verticalHeader()->setVisible(false);
        table->verticalHeader()->setDefaultSectionSize(24);
        // 表格不自己滚：高度按行数长出来（见 refreshWordTable），需要滚动时交给整页，
        // 否则滚轮在表上只会滚表、翻不到下一张词典卡片。
        table->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        table->setMinimumHeight(84);
        table->setContextMenuPolicy(Qt::CustomContextMenu);
        table->setToolTip(tr("在这个表上右键：添加、重命名、删除、启用/禁用。"));
        QHeaderView *header = table->horizontalHeader();
        header->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        header->setSectionResizeMode(kColumnText, QHeaderView::Stretch);
        for (int column = 2; column < table->columnCount(); ++column)
            header->setSectionResizeMode(column, QHeaderView::ResizeToContents);

        connect(table, &QTableWidget::customContextMenuRequested, this,
                [this, table, group = spec.group](const QPoint &pos) {
                    showWordMenu(table, group, pos);
                });
        // 用 cellClicked 而不是 itemChanged 接勾选：itemChanged 只反映“勾选态被改了”，
        // 实机上点勾选框经常只选中该行、勾选态没动，于是点了没反应；按“格子被点”接，
        // 两条路都能走到一次确定的启停。
        connect(table, &QTableWidget::cellClicked, this,
                &SourceParserSettingsDialog::onWordCellClicked);

        cardLayout->addWidget(table, 1);
        m_wordTable[slot] = table;

        // 卡片按内容取高，不参与纵向拉伸：拉伸留给末尾的弹簧，否则窗口一高
        // 三张表就会平摊全部空白，底部按钮被顶出屏幕。
        ui->layout_wordCards->addWidget(card, 0);
    }

    buildRuleCard();
    ui->layout_wordCards->addStretch(1);
}

/// @brief 页面路径片段与站点覆盖：只读展示，不能在这里改。
void SourceParserSettingsDialog::buildRuleCard()
{
    // 详情/播放路径片段和站点覆盖都是“实测出来的常量表”，改它们等于改探测行为，
    // 一旦在界面上可编辑，用户改坏一个字就会整站解析失败且无法解释。
    // 所以这里只读：让人看得见现在认哪些写法、覆盖了哪些站，去掉背后的黑箱。
    QFrame *card = new QFrame(ui->words_container);
    card->setObjectName(QStringLiteral("settingsCard"));
    card->setFrameShape(QFrame::NoFrame);
    card->setAttribute(Qt::WA_StyledBackground, true);
    card->style()->unpolish(card);
    card->style()->polish(card);

    QVBoxLayout *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(16, 10, 16, 10);
    cardLayout->setSpacing(6);

    QLabel *title = new QLabel(card);
    title->setObjectName(QStringLiteral("label_sectionTitle"));
    title->setText(tr("页面路径片段与站点覆盖（只读）"));
    cardLayout->addWidget(title);

    QLabel *hint = new QLabel(card);
    hint->setObjectName(QStringLiteral("label_hint"));
    hint->setWordWrap(true);
    hint->setTextFormat(Qt::PlainText);
    hint->setText(tr("影视站靠“网址长什么样”认出详情页和播放页，靠站点覆盖跳过盲试。"
                     "这些片段写在 probe-rules.json 里，界面只做展示，避免误改后整站解析失败。"));
    cardLayout->addWidget(hint);

    QPlainTextEdit *view = new QPlainTextEdit(card);
    view->setReadOnly(true);
    view->setFrameShape(QFrame::NoFrame);
    view->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    // 固定高 + 自身滚动：片段和站点可能继续增加，卡片不能跟着无限长高。
    // 高度只给 96 px：这一卡是“看得见就行”，不能把窗口再顶高一大截。
    view->setFixedHeight(96);

    const QStringList detail = ProbeWords::videoDetailPatterns();
    const QStringList play = ProbeWords::videoPlayPatterns();
    const QStringList sid = ProbeWords::videoSidPatterns();
    const QVector<ProbeWords::SiteRule> sites = ProbeWords::siteRules();

    QStringList lines;
    lines << tr("详情页片段 %1 条：%2").arg(detail.size()).arg(detail.join(QStringLiteral("、")));
    lines << tr("播放页片段 %1 条：%2").arg(play.size()).arg(play.join(QStringLiteral("、")));
    lines << tr("线路号片段 %1 条：%2").arg(sid.size()).arg(sid.join(QStringLiteral("、")));
    if (sites.isEmpty()) {
        lines << tr("站点覆盖：无（全部走首页表单/脚本发现 + 语料猜测）");
    } else {
        lines << tr("站点覆盖 %1 个：%2").arg(sites.size()).arg([&sites]() {
            QStringList hosts;
            for (const ProbeWords::SiteRule &rule : sites)
                hosts << rule.host;
            return hosts.join(QStringLiteral("、"));
        }());
    }
    view->setPlainText(lines.join(QLatin1Char('\n')));
    cardLayout->addWidget(view);

    ui->layout_wordCards->addWidget(card, 0);
}

void SourceParserSettingsDialog::refreshWordTables()
{
    // 一次性读盘再分发：五张表必须基于同一份快照，否则用户新增的词可能只出现在一张表里。
    m_words = ProbeWords::entries();
    for (const ProbeWords::Group group : {ProbeWords::Group::Keyword,
                                          ProbeWords::Group::HomeWord,
                                          ProbeWords::Group::KeywordField,
                                          ProbeWords::Group::VideoHomeWord,
                                          ProbeWords::Group::VideoPathWord}) {
        refreshWordTable(group);
    }
    MVP_LOG_INFO(lcSourceParserSettings) << "探测词典面板已刷新，共" << m_words.size() << "条";
}

void SourceParserSettingsDialog::refreshWordTable(ProbeWords::Group group)
{
    QTableWidget *table = m_wordTable[static_cast<int>(group)];
    if (table == nullptr)
        return;

    // 只按内存里的 m_words 重画：增删词时不能再去读盘，否则用户尚未保存的
    // 勾选状态会被上次落盘的内容盖回去。
    m_updatingWords = true;

    QVector<int> indexes;
    int enabledCount = 0;
    for (int index = 0; index < m_words.size(); ++index) {
        if (m_words.at(index).group != group)
            continue;
        indexes.append(index);
        if (m_words.at(index).enabled)
            ++enabledCount;
    }

    const int sourceColumn = table->columnCount() - 1;
    table->setRowCount(indexes.size());
    for (int row = 0; row < indexes.size(); ++row) {
        const ProbeWords::Entry &entry = m_words.at(indexes.at(row));

        QTableWidgetItem *check = new QTableWidgetItem;
        // 必须带 ItemIsSelectable：只给 Enabled|UserCheckable 时，视图把这一格当成
        // “不可选中”的格子，按下不会记成一次有效点击，cellClicked 根本不发信号，
        // 实机上就是“点启用格毫无反应”。勾选仍然只靠 cellClicked 自己翻，
        // 因为 NoEditTriggers 会让视图默认的勾选翻转失效。
        check->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        check->setCheckState(entry.enabled ? Qt::Checked : Qt::Unchecked);
        table->setItem(row, 0, check);

        QTableWidgetItem *text = new QTableWidgetItem(entry.text);
        text->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        text->setData(Qt::UserRole, entry.key());
        table->setItem(row, kColumnText, text);

        if (table->columnCount() == 4) {
            QTableWidgetItem *type = new QTableWidgetItem(typeTitle(entry.type));
            type->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            table->setItem(row, 2, type);
        }

        QTableWidgetItem *origin =
            new QTableWidgetItem(entry.builtin ? tr("内置") : tr("自定义"));
        origin->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        table->setItem(row, sourceColumn, origin);
    }

    QLabel *title = m_wordTitle[static_cast<int>(group)];
    if (title != nullptr) {
        title->setText(tr("%1（%2 条，启用 %3）")
                           .arg(ProbeWords::groupTitle(group))
                           .arg(indexes.size())
                           .arg(enabledCount));
    }

    // 表高跟着行数走：一行不落地露出来，窗口高度才能由“内容总高”算出来，
    // 而不是靠给表拍一个固定的 84~120 再靠表内滚动条去藏词条。
    const int headerHeight = table->horizontalHeader()->sizeHint().height();
    const int rowsHeight = table->rowCount() * table->verticalHeader()->defaultSectionSize();
    table->setFixedHeight(
        qMax(84, headerHeight + rowsHeight + 2 * table->frameWidth() + 4));

    m_updatingWords = false;

    // 卡片已经是固定高的表，撑不下时必须让滚动区知道“内容有多高”，否则
    // 滚动区会把卡片压扁、表被卡片边框裁掉（实机就是这么露了半行）。
    ui->words_container->setMinimumHeight(wordCardsNaturalHeight());
}

int SourceParserSettingsDialog::wordCardsNaturalHeight() const
{
    // 三张卡片都按内容取高（表格已经按行数定了固定高），这里只是把它们的
    // 真实高度加起来，作为“词典区完整露出来需要多少像素”的答案。
    const QVBoxLayout *cards = ui->layout_wordCards;
    int height = cards->contentsMargins().top() + cards->contentsMargins().bottom();
    for (int i = 0; i < cards->count(); ++i) {
        const QLayoutItem *item = cards->itemAt(i);
        if (item->widget() != nullptr)
            height += item->widget()->sizeHint().height();
        if (i > 0)
            height += cards->spacing();
    }
    return height;
}

void SourceParserSettingsDialog::adjustDialogSize()
{
    const QMargins margins = ui->layout_root->contentsMargins();
    const int textWidth = qMax(320, width() - margins.left() - margins.right());

    // 内容总高 = 表单 + 提示 + 词典卡片 + 按钮 + 间距。词典区换成卡片的自然高度，
    // 因为滚动区自己的 sizeHint 只有最小高度，算不出“全部露出来要多少”。
    int desiredHeight = margins.top() + margins.bottom();
    int counted = 0;
    for (int i = 0; i < ui->layout_root->count(); ++i) {
        QLayoutItem *item = ui->layout_root->itemAt(i);
        int height = 0;
        if (item->widget() == ui->scroll_words) {
            height = wordCardsNaturalHeight() + 2 * ui->scroll_words->frameWidth();
        } else if (const QLayout *childLayout = item->layout()) {
            height = childLayout->sizeHint().height();
        } else if (const QWidget *child = item->widget()) {
            height = child->hasHeightForWidth() ? child->heightForWidth(textWidth)
                                                : child->sizeHint().height();
        } else if (item->spacerItem() != nullptr) {
            height = item->sizeHint().height();
        }
        desiredHeight += height;
        if (++counted > 1)
            desiredHeight += ui->layout_root->spacing();
    }

    const QScreen *screen = QGuiApplication::primaryScreen();
    const QRect available = screen != nullptr ? screen->availableGeometry() : QRect(0, 0, 1280, 800);
    // 用户看到的“可用高度”是客户区之外的整屏：标题栏和边框得先扣掉，
    // 否则窗口本体贴到任务栏时，底部的确定按钮还是会被盖住。
    const int frameHeight = style()->pixelMetric(QStyle::PM_TitleBarHeight) +
                            2 * style()->pixelMetric(QStyle::PM_DefaultFrameWidth) + 6;
    const int maxWidth = qMax(640, available.width() - 16);
    const int maxHeight = qMax(420, available.height() - frameHeight - 10);
    const int minHeight = qMin(520, maxHeight);

    setMinimumSize(qMin(780, maxWidth), minHeight);

    // 首次打开：内容多高就开多高，装不下再被屏幕截断（此时由词典区滚动兜住）。
    // 之后增删词只往大里长，不把用户手动拉过的窗口尺寸强行收回去。
    int targetWidth = m_sizeAdjusted ? qMax(width(), 880) : 880;
    int targetHeight = m_sizeAdjusted ? qMax(height(), desiredHeight) : desiredHeight;
    targetWidth = qMin(targetWidth, maxWidth);
    targetHeight = qBound(minHeight, targetHeight, maxHeight);
    resize(targetWidth, targetHeight);
    m_sizeAdjusted = true;

    MVP_LOG_INFO(lcSourceParserSettings) << "解析器配置窗口按内容定尺寸：需要" << desiredHeight
                                         << "px，可用" << maxHeight << "px，最终"
                                         << targetHeight << "px";
}

void SourceParserSettingsDialog::showWordMenu(QTableWidget *table, ProbeWords::Group group,
                                              const QPoint &pos)
{
    const int row = table->rowAt(pos.y());
    QTableWidgetItem *textItem = row >= 0 ? table->item(row, kColumnText) : nullptr;
    const QString key = textItem != nullptr ? textItem->data(Qt::UserRole).toString() : QString();
    const int index = key.isEmpty() ? -1 : indexOfKey(key);

    QMenu menu(this);

    // 添加：试搜关联词要先定类型（音乐/影视/通用），另两张词典对两种类型都生效。
    if (group == ProbeWords::Group::Keyword) {
        QMenu *addMenu = menu.addMenu(tr("添加词条"));
        addMenu->addAction(tr("添加音乐试搜词…"), this, [this, group]() {
            addWord(group, QStringLiteral("music"));
        });
        addMenu->addAction(tr("添加影视试搜词…"), this, [this, group]() {
            addWord(group, QStringLiteral("video"));
        });
        addMenu->addAction(tr("添加通用试搜词…"), this, [this, group]() {
            addWord(group, QStringLiteral("any"));
        });
    } else {
        menu.addAction(tr("添加词条…"), this, [this, group]() {
            addWord(group, QStringLiteral("any"));
        });
    }

    if (index >= 0) {
        const ProbeWords::Entry entry = m_words.at(index);
        menu.addSeparator();
        if (entry.builtin) {
            // 内置词的“不能改”写在菜单项里，比弹窗解释更省事。
            QAction *renameAction = menu.addAction(tr("重命名…（内置词不可修改）"));
            renameAction->setEnabled(false);
            QAction *removeAction = menu.addAction(tr("删除（内置词不可删除）"));
            removeAction->setEnabled(false);
        } else {
            menu.addAction(tr("重命名…"), this, [this, key]() { renameWord(key); });
            menu.addAction(tr("删除"), this, [this, key]() { removeWord(key); });
        }
        menu.addSeparator();
        menu.addAction(entry.enabled ? tr("停用") : tr("启用"), this, [this, key]() {
            toggleWord(key);
        });
    }

    menu.exec(table->viewport()->mapToGlobal(pos));
}

int SourceParserSettingsDialog::indexOfKey(const QString &key) const
{
    for (int index = 0; index < m_words.size(); ++index) {
        if (m_words.at(index).key() == key)
            return index;
    }
    return -1;
}

void SourceParserSettingsDialog::addWord(ProbeWords::Group group, const QString &type)
{
    // 自己搭 QInputDialog 而不是用静态 getText：静态版本按钮走平台默认文案，
    // 中文界面里会冒出英文 OK / Cancel。
    QInputDialog dialog(this);
    dialog.setWindowTitle(tr("添加词条"));
    dialog.setLabelText(tr("要加入“%1”的词：").arg(ProbeWords::groupTitle(group)));
    dialog.setOkButtonText(tr("确定"));
    dialog.setCancelButtonText(tr("取消"));
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QString text = dialog.textValue().trimmed();
    if (text.isEmpty())
        return;

    ProbeWords::Entry entry;
    entry.group = group;
    entry.text = text;
    entry.type = group == ProbeWords::Group::Keyword ? type : QStringLiteral("any");
    entry.builtin = false;
    entry.enabled = true;
    normalizeEntry(&entry);

    if (indexOfKey(entry.key()) >= 0) {
        QMessageBox::information(
            this, tr("词条已存在"),
            tr("“%1”已经在“%2”里了，不需要重复添加。")
                .arg(entry.text, ProbeWords::groupTitle(group)));
        return;
    }

    const QString key = entry.key();
    m_words.append(entry);
    MVP_LOG_INFO(lcSourceParserSettings) << "新增探测词" << entry.text
                                         << ProbeWords::groupTitle(group);
    refreshWordTable(group);
    selectRowForKey(m_wordTable[static_cast<int>(group)], key);
    // 新词让表变高，窗口跟着长（不会超过屏幕可用高度）。
    adjustDialogSize();
}

void SourceParserSettingsDialog::renameWord(const QString &key)
{
    const int index = indexOfKey(key);
    if (index < 0)
        return;
    const ProbeWords::Entry &entry = m_words.at(index);
    if (entry.builtin)
        return;

    // 同 addWord：自己搭对话框，把按钮文案写成中文。
    QInputDialog dialog(this);
    dialog.setWindowTitle(tr("重命名词条"));
    dialog.setLabelText(tr("新的词条内容："));
    dialog.setTextValue(entry.text);
    dialog.setOkButtonText(tr("确定"));
    dialog.setCancelButtonText(tr("取消"));
    if (dialog.exec() != QDialog::Accepted)
        return;
    const QString text = dialog.textValue().trimmed();
    if (text.isEmpty())
        return;

    ProbeWords::Entry candidate = entry;
    candidate.text = text;
    normalizeEntry(&candidate);
    if (candidate.text == entry.text)
        return;

    if (indexOfKey(candidate.key()) >= 0) {
        QMessageBox::information(
            this, tr("词条已存在"),
            tr("“%1”已经在“%2”里了，请换一个词。")
                .arg(candidate.text, ProbeWords::groupTitle(entry.group)));
        return;
    }

    const ProbeWords::Group group = entry.group;
    m_words[index].text = candidate.text;
    m_words[index].type = candidate.type;
    MVP_LOG_INFO(lcSourceParserSettings) << "重命名探测词" << entry.text << "->"
                                         << candidate.text;
    refreshWordTable(group);
    selectRowForKey(m_wordTable[static_cast<int>(group)], candidate.key());
}

void SourceParserSettingsDialog::removeWord(const QString &key)
{
    const int index = indexOfKey(key);
    if (index < 0)
        return;
    const ProbeWords::Entry entry = m_words.at(index);
    if (entry.builtin)
        return;

    MVP_LOG_INFO(lcSourceParserSettings) << "删除自定义探测词" << entry.text;
    m_words.removeAt(index);
    refreshWordTable(entry.group);
    adjustDialogSize();
}

void SourceParserSettingsDialog::toggleWord(const QString &key)
{
    const int index = indexOfKey(key);
    if (index < 0)
        return;
    m_words[index].enabled = !m_words.at(index).enabled;
    MVP_LOG_INFO(lcSourceParserSettings) << (m_words.at(index).enabled ? "启用" : "停用")
                                         << "探测词" << m_words.at(index).text;
    refreshWordTable(m_words.at(index).group);
}

void SourceParserSettingsDialog::onWordCellClicked(int row, int column)
{
    if (m_updatingWords || column != 0)
        return;
    QTableWidget *table = qobject_cast<QTableWidget *>(sender());
    if (table == nullptr)
        return;
    const QTableWidgetItem *textItem = table->item(row, kColumnText);
    const QTableWidgetItem *checkItem = table->item(row, 0);
    if (textItem == nullptr || checkItem == nullptr)
        return;
    const int index = indexOfKey(textItem->data(Qt::UserRole).toString());
    if (index < 0)
        return;

    // 点下去以后勾选态有两种可能：Qt 已经自己翻了一次（按新状态采纳），
    // 或者压根没翻（那就当成一次点击自己翻），两种都只会得到一次启停。
    const bool checkState = checkItem->checkState() == Qt::Checked;
    const bool nowEnabled = checkState != m_words.at(index).enabled ? checkState
                                                                    : !m_words.at(index).enabled;
    const ProbeWords::Group group = m_words.at(index).group;
    m_words[index].enabled = nowEnabled;
    MVP_LOG_INFO(lcSourceParserSettings) << (nowEnabled ? "启用" : "停用")
                                         << "探测词" << m_words.at(index).text;

    // 不能在表格自己的点击信号里重建它的行，延到本轮事件派发结束后再重画。
    QTimer::singleShot(0, this, [this, group]() { refreshWordTable(group); });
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
