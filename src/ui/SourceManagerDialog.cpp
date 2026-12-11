/// @file SourceManagerDialog.cpp
/// @brief 搜索源列表、批量新增/更新与外部解析器配置入口。
#include "ui/SourceManagerDialog.h"

#include "net/SourcePackage.h"
#include "net/SourceRegistry.h"
#include "settings/AppSettings.h"
#include "ui/SourceParserSettingsDialog.h"
#include "ui/SourceProbeDialog.h"
#include "ui/ThemeManager.h"
#include "ui_SourceManagerDialog.h"
#include "util/Logging.h"

#include <QAbstractButton>
#include <QAction>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLabel>
#include <QListWidget>
#include <QLoggingCategory>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScreen>
#include <QUrl>

Q_LOGGING_CATEGORY(lcSourceManagerDialog, "mvp.ui.sources")

namespace {
/// 与 SourcePackage 的解析上限保持一致，避免先把超大文件读进内存。
constexpr qint64 kMaxImportBytes = 8 * 1024 * 1024;
} // namespace

SourceManagerDialog::SourceManagerDialog(SourceRegistry *registry, QWidget *parent,
                                         bool deferCommit)
    : QDialog(parent)
    , ui(new Ui::SourceManagerDialog)
    , m_registry(registry)
    , m_deferCommit(deferCommit)
{
    MVP_LOG_INFO(lcSourceManagerDialog) << "初始化源管理窗口，延迟提交" << deferCommit;
    ui->setupUi(this);
    setModal(true);

    const QRect available = screen() != nullptr ? screen()->availableGeometry()
                                                : QRect(0, 0, 1280, 800);
    setMaximumSize(available.width(), available.height() - 20);
    resize(qMin(820, available.width() - 40), qMin(620, available.height() - 60));
    if (available.height() <= 800) {
        ui->layout_root->setContentsMargins(12, 8, 12, 6);
        ui->layout_root->setSpacing(6);
        ui->list_music->setMinimumHeight(140);
        ui->list_video->setMinimumHeight(140);
    }

    if (m_registry != nullptr)
        m_drafts = m_registry->sources();

    m_parserSettings.command = AppSettings::sourceParserCommand();
    m_parserSettings.arguments = AppSettings::sourceParserArguments();
    m_parserSettings.timeoutMs = qBound(5000, AppSettings::sourceParserTimeoutMs(), 600000);

    bindUi();
    refreshParserSummary();
    reloadLists();
    ThemeManager::instance().applyWindowChrome(this);
}

SourceManagerDialog::~SourceManagerDialog()
{
    delete ui;
}

void SourceManagerDialog::bindUi()
{
    m_music = ui->list_music;
    m_video = ui->list_video;
    m_parserLabel = ui->label_parserSummary;
    m_btnParserConfig = ui->btn_parserConfig;
    m_btnAdd = ui->btn_add;
    m_btnRefresh = ui->btn_refresh;

    m_btnAdd->setToolTip(tr("打开批量探测窗口：一行一个站点，可一次加入多个源。"));
    m_btnRefresh->setToolTip(tr("重新探测当前选中源，确认后覆盖其配置；内置源不可覆盖。"));
    m_btnParserConfig->setToolTip(tr("配置外部解析器命令、参数模板和单站点超时。"));
    ui->btn_import->setToolTip(tr("从本机配置文件导入搜索源；可选择合并或替换当前草稿。"));
    ui->btn_export->setToolTip(tr("把当前搜索源导出为配置包，便于备份或分享。"));
    ui->label_parserHint->setText(
        tr("解析器必须是无界面的命令行程序：读取参数、向 stdout 输出 JSON，不在主程序里弹窗。"));

    // 说明书随包放在 resources/SPLRead.md，这里给一条固定入口，用户不必自己去包里翻文件。
    // 文件不存在时不报错，只降级成文字提示，避免便携包被裁掉资源后界面变成死链。
    m_parserDoc = new QLabel(this);
    m_parserDoc->setObjectName(QStringLiteral("label_hint"));
    m_parserDoc->setWordWrap(true);
    m_parserDoc->setTextInteractionFlags(Qt::TextBrowserInteraction);
    ui->layout_parserCard->addWidget(m_parserDoc);
    const QString docPath = QDir::cleanPath(QCoreApplication::applicationDirPath()
                                            + QStringLiteral("/resources/SPLRead.md"));
    if (QFileInfo::exists(docPath)) {
        m_parserDoc->setText(tr("使用说明请查阅：<a href=\"doc://open\">resources/SPLRead.md</a>"
                                "（点击打开）"));
        m_parserDoc->setToolTip(docPath);
        connect(m_parserDoc, &QLabel::linkActivated, this, [docPath]() {
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(docPath)))
                MVP_LOG_WARNING(lcSourceManagerDialog) << "打开说明书失败" << docPath;
        });
    } else {
        m_parserDoc->setText(
            tr("未找到 resources/SPLRead.md：发布包可能缺文件，可查看仓库里的 docs/SPLRead.md。"));
        MVP_LOG_WARNING(lcSourceManagerDialog) << "说明书缺失" << docPath;
    }

    connect(m_btnAdd, &QPushButton::clicked, this, &SourceManagerDialog::onAdd);
    connect(m_btnRefresh, &QPushButton::clicked, this,
            &SourceManagerDialog::onRefreshSelected);
    connect(m_btnParserConfig, &QPushButton::clicked, this,
            &SourceManagerDialog::openParserConfig);
    connect(ui->btn_import, &QPushButton::clicked, this,
            &SourceManagerDialog::onImportPackage);
    connect(ui->btn_export, &QPushButton::clicked, this,
            &SourceManagerDialog::onExportPackage);
    connect(ui->btn_cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(ui->btn_save, &QPushButton::clicked, this, &SourceManagerDialog::accept);
    // 两列共用同一套处理：选中只记 id，勾选按 id 反查草稿。
    for (QListWidget *list : {m_music, m_video}) {
        connect(list, &QListWidget::currentItemChanged, this,
                [this](QListWidgetItem *current, QListWidgetItem *) {
                    onCurrentItemChanged(current);
                });
        connect(list, &QListWidget::itemChanged, this, &SourceManagerDialog::onItemChanged);
        connect(list, &QListWidget::customContextMenuRequested, this,
                &SourceManagerDialog::onListContextMenu);
    }
}

void SourceManagerDialog::setDraftSources(const QVector<SourceConfig> &sources)
{
    m_drafts = sources;
    reloadLists();
}

void SourceManagerDialog::setParserSettings(const SourceParserSettings &settings)
{
    m_parserSettings = settings;
    m_parserSettings.timeoutMs = qBound(5000, m_parserSettings.timeoutMs, 600000);
    m_parserDirty = false;
    refreshParserSummary();
    updateActions();
}

void SourceManagerDialog::reloadLists(const QString &selectId)
{
    m_updating = true;
    m_music->clear();
    m_video->clear();
    QListWidgetItem *toSelect = nullptr;
    for (const SourceConfig &config : m_drafts) {
        QListWidget *list = config.mediaType == MediaType::Video ? m_video : m_music;
        QStringList tags;
        if (config.builtin)
            tags.append(tr("内置"));
        tags.append(config.mediaType == MediaType::Video ? tr("视频") : tr("音乐"));
        const QString text = QStringLiteral("%1  ·  %2")
                                 .arg(config.name, tags.join(QStringLiteral(" / ")));
        QListWidgetItem *item = new QListWidgetItem(text, list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(config.enabled ? Qt::Checked : Qt::Unchecked);
        item->setData(Qt::UserRole, config.id);
        QString tooltip = QStringLiteral("%1\n%2")
                              .arg(config.id, config.kindLabel());
        // 内置源由程序维护，提示只保留 ID 与类型；内部地址不以明文暴露在界面上。
        if (!config.builtin && !config.urlTemplate.isEmpty())
            tooltip += QLatin1Char('\n') + config.urlTemplate;
        item->setToolTip(tooltip);
        if (!selectId.isEmpty() && config.id == selectId)
            toSelect = item;
    }
    // 重建期间两个列表都会发 currentItemChanged(-1)，先解除 updating 再选，
    // 但真正选中前不能再让空信号把 m_selectedId 清掉。
    if (toSelect == nullptr) {
        if (m_music->count() > 0)
            toSelect = m_music->item(0);
        else if (m_video->count() > 0)
            toSelect = m_video->item(0);
    }
    if (toSelect != nullptr) {
        toSelect->listWidget()->setCurrentItem(toSelect);
        m_selectedId = toSelect->data(Qt::UserRole).toString();
        m_selectedList = toSelect->listWidget();
    } else {
        m_selectedId.clear();
        m_selectedList = nullptr;
    }
    m_updating = false;
    updateActions();
}

void SourceManagerDialog::onCurrentItemChanged(QListWidgetItem *current)
{
    if (m_updating || current == nullptr)
        return;
    m_selectedId = current->data(Qt::UserRole).toString();
    m_selectedList = current->listWidget();
    updateActions();
}

int SourceManagerDialog::currentIndex() const
{
    if (m_selectedId.isEmpty())
        return -1;
    for (int i = 0; i < m_drafts.size(); ++i) {
        if (m_drafts.at(i).id == m_selectedId)
            return i;
    }
    return -1;
}

void SourceManagerDialog::updateActions()
{
    const int index = currentIndex();
    const bool canRefresh = index >= 0 && !m_drafts.at(index).builtin;
    m_btnRefresh->setEnabled(canRefresh);
    m_btnAdd->setEnabled(!m_parserSettings.command.trimmed().isEmpty());
}

void SourceManagerDialog::onItemChanged(QListWidgetItem *item)
{
    if (m_updating || item == nullptr)
        return;
    const QString id = item->data(Qt::UserRole).toString();
    int index = -1;
    for (int i = 0; i < m_drafts.size(); ++i) {
        if (m_drafts.at(i).id == id) {
            index = i;
            break;
        }
    }
    if (index < 0)
        return;

    const bool wantsEnabled = item->checkState() == Qt::Checked;
    if (wantsEnabled && !m_drafts.at(index).enabled
        && m_drafts.at(index).kind == QLatin1String("external")) {
        const auto answer = QMessageBox::question(
            this, tr("启用外部解析器源"),
            tr("启用后，搜索时会在本机执行这个源配置的外部命令。确认启用“%1”吗？")
                .arg(m_drafts.at(index).name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            m_updating = true;
            item->setCheckState(Qt::Unchecked);
            m_updating = false;
            return;
        }
    }
    if (m_drafts.at(index).enabled == wantsEnabled)
        return;
    m_drafts[index].enabled = wantsEnabled;
    ui->label_status->setText(tr("已修改启用状态，保存后生效。"));
}

void SourceManagerDialog::onAdd()
{
    if (m_parserSettings.command.trimmed().isEmpty()) {
        MVP_LOG_WARNING(lcSourceManagerDialog) << "新增源前未配置外部解析器";
        QMessageBox::warning(this, tr("缺少解析器"),
                             tr("请先配置外部解析器命令，再新增源。"));
        return;
    }

    SourceProbeDialog dialog(MediaType::Music, QString(), tr("新增搜索源"),
                             m_parserSettings, this, QStringLiteral("add"));
    if (dialog.exec() != QDialog::Accepted)
        return;

    const QVector<SourceConfig> configs = dialog.probedConfigs();
    if (configs.isEmpty())
        return;

    int firstAdded = m_drafts.size();
    for (SourceConfig config : configs) {
        config.id = uniqueId(config.id);
        config.enabled = true;
        config.builtin = false;
        m_drafts.append(config);
    }
    const int added = m_drafts.size() - firstAdded;
    MVP_LOG_INFO(lcSourceManagerDialog) << "新增搜索源" << added;
    reloadLists(added > 0 ? m_drafts.at(firstAdded).id : QString());
    ui->label_status->setText(
        tr("已添加 %1 个源，保存后生效。").arg(added));
}

void SourceManagerDialog::onRefreshSelected()
{
    const int index = currentIndex();
    if (index < 0)
        return;
    if (m_drafts.at(index).builtin) {
        QMessageBox::information(this, tr("内置源"),
                                 tr("内置源由程序维护，不能通过外部解析器覆盖。"));
        return;
    }
    if (m_parserSettings.command.trimmed().isEmpty()) {
        MVP_LOG_WARNING(lcSourceManagerDialog) << "更新源前未配置外部解析器";
        QMessageBox::warning(this, tr("缺少解析器"),
                             tr("请先配置外部解析器命令，再更新源。"));
        return;
    }

    const SourceConfig existing = m_drafts.at(index);
    QUrl site(existing.urlTemplate);
    QString initialUrl;
    if (site.isValid() && !site.host().isEmpty())
        initialUrl = site.scheme() + QStringLiteral("://") + site.host()
            + QStringLiteral("/");

    SourceProbeDialog dialog(existing.mediaType, initialUrl,
                             tr("更新搜索源：%1").arg(existing.name),
                             m_parserSettings, this, QStringLiteral("update"));
    if (dialog.exec() != QDialog::Accepted)
        return;

    const QVector<SourceConfig> configs = dialog.probedConfigs();
    if (configs.size() != 1) {
        QMessageBox::warning(this, tr("更新失败"),
                             tr("更新模式需要且只能返回一个有效源配置。"));
        return;
    }

    SourceConfig config = configs.first();
    config.id = existing.id;
    config.enabled = existing.enabled;
    config.builtin = false;
    // 媒体类型可能被探测结果改写（用户换方向更新），重建两列而不是只改了单列。
    m_drafts[index] = config;
    reloadLists(config.id);
    MVP_LOG_INFO(lcSourceManagerDialog) << "更新搜索源" << config.name << config.id;
    ui->label_status->setText(tr("已更新“%1”，保存后生效。").arg(config.name));
}

void SourceManagerDialog::onRemoveSelected()
{
    const int index = currentIndex();
    if (index < 0)
        return;
    if (m_drafts.at(index).builtin) {
        QMessageBox::information(this, tr("内置源"), tr("内置源不能删除。"));
        return;
    }
    if (QMessageBox::question(this, tr("删除搜索源"),
                              tr("确定删除“%1”吗？").arg(m_drafts.at(index).name),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes) {
        return;
    }
    m_drafts.removeAt(index);
    MVP_LOG_INFO(lcSourceManagerDialog) << "删除搜索源" << index;
    // 删除后把选中落到同位置的邻居，避免每次都跳回列表第一项。
    const int neighbor = index + 1 < m_drafts.size() ? index + 1
                                                     : (index - 1 >= 0 ? index - 1 : -1);
    reloadLists(neighbor >= 0 ? m_drafts.at(neighbor).id : QString());
    ui->label_status->setText(tr("已删除源，保存后生效。"));
}

void SourceManagerDialog::onListContextMenu(const QPoint &pos)
{
    // 两列各自弹菜单，位置必须按发出信号的列表换算。
    QListWidget *list = qobject_cast<QListWidget *>(sender());
    if (list == nullptr)
        list = m_music;
    QListWidgetItem *item = list->itemAt(pos);
    if (item != nullptr)
        list->setCurrentItem(item);
    const int index = currentIndex();
    QMenu menu(this);
    QAction *removeAction = menu.addAction(tr("删除所选源"));
    removeAction->setEnabled(index >= 0 && !m_drafts.at(index).builtin);
    connect(removeAction, &QAction::triggered, this, &SourceManagerDialog::onRemoveSelected);
    menu.exec(list->mapToGlobal(pos));
}

QString SourceManagerDialog::uniqueId(const QString &preferred) const
{
    QString base = preferred.trimmed().toLower();
    base.replace(QRegularExpression(QStringLiteral("[^a-z0-9_\\-]+")), QStringLiteral("_"));
    while (base.startsWith(QLatin1Char('_')))
        base.remove(0, 1);
    while (base.endsWith(QLatin1Char('_')))
        base.chop(1);
    if (base.isEmpty())
        base = QStringLiteral("source");

    auto taken = [this](const QString &candidate) {
        for (const SourceConfig &config : m_drafts) {
            if (config.id == candidate)
                return true;
        }
        return false;
    };
    if (!taken(base))
        return base;
    for (int suffix = 2; suffix < 1000; ++suffix) {
        const QString candidate = base + QLatin1Char('_') + QString::number(suffix);
        if (!taken(candidate))
            return candidate;
    }
    return base + QStringLiteral("_") + QString::number(QDateTime::currentMSecsSinceEpoch());
}

void SourceManagerDialog::openParserConfig()
{
    SourceParserSettingsDialog dialog(m_parserSettings, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    m_parserSettings = dialog.parserSettings();
    m_parserDirty = true;
    refreshParserSummary();
    updateActions();
    ui->label_status->setText(m_deferCommit
                                  ? tr("解析器配置已修改，回到系统设置点“保存”后写入。")
                                  : tr("解析器配置已修改，点“保存”后写入设置。"));
}

void SourceManagerDialog::refreshParserSummary()
{
    if (m_parserSettings.command.trimmed().isEmpty()) {
        m_parserLabel->setText(tr("尚未配置外部解析器，新增/更新源不可用。"));
        m_parserLabel->setToolTip(QString());
        return;
    }
    m_parserLabel->setText(
        tr("命令：%1\n参数：%2\n单站点超时：%3 秒")
            .arg(m_parserSettings.command,
                 m_parserSettings.arguments.isEmpty() ? tr("（空）") : m_parserSettings.arguments)
            .arg(m_parserSettings.timeoutMs / 1000));
    m_parserLabel->setToolTip(
        tr("参数占位符：{site}/{url} 站点地址，{type} video/music，{mode} add/update。"));
}

void SourceManagerDialog::saveParserSettings() const
{
    AppSettings::setSourceParserCommand(m_parserSettings.command.trimmed());
    AppSettings::setSourceParserArguments(m_parserSettings.arguments.trimmed());
    AppSettings::setSourceParserTimeoutMs(m_parserSettings.timeoutMs);
}

/// @brief 选择导入方式；取消返回 false。
bool SourceManagerDialog::chooseImportMode(int sourceCount, const QString &origin,
                                           SourceImportMode *mode)
{
    if (mode == nullptr)
        return false;

    QMessageBox box(this);
    box.setWindowTitle(tr("导入搜索源"));
    box.setText(tr("“%1”包含 %2 个源。要合并到当前列表，还是替换全部？")
                    .arg(origin)
                    .arg(sourceCount));
    box.setInformativeText(
        tr("合并会保留现有源和启用状态；替换会清空当前列表（包括内置源）。"
           "外部解析器源导入后保持停用。"));
    auto *mergeButton = box.addButton(tr("合并"), QMessageBox::AcceptRole);
    auto *replaceButton = box.addButton(tr("替换全部"), QMessageBox::DestructiveRole);
    box.addButton(tr("取消"), QMessageBox::RejectRole);
    box.exec();
    if (box.clickedButton() == mergeButton)
        *mode = SourceImportMode::Merge;
    else if (box.clickedButton() == replaceButton)
        *mode = SourceImportMode::Replace;
    else
        return false;
    return true;
}

/// @brief 把导入源应用到草稿，统一走合并/替换确认。
void SourceManagerDialog::applyImportedSources(const QVector<SourceConfig> &sources,
                                               const QStringList &warnings,
                                               const QString &origin)
{
    if (sources.isEmpty()) {
        QMessageBox::information(this, tr("没有可导入的源"),
                                 tr("“%1”没有提供有效搜索源。").arg(origin));
        return;
    }

    if (!warnings.isEmpty()) {
        QStringList shown = warnings.mid(0, 8);
        if (warnings.size() > shown.size())
            shown.append(tr("……另有 %1 条提示").arg(warnings.size() - shown.size()));
        QMessageBox::information(this, tr("配置包提示"), shown.join(QLatin1Char('\n')));
    }

    SourceImportMode mode = SourceImportMode::Merge;
    if (!chooseImportMode(sources.size(), origin, &mode))
        return;

    const SourceImportResult result = mergeImportedSources(m_drafts, sources, mode);
    m_drafts = result.sources;
    reloadLists(sources.first().id);

    QString status = tr("已应用“%1”：新增 %2，更新 %3，跳过 %4。保存后生效。")
                         .arg(origin)
                         .arg(result.added)
                         .arg(result.updated)
                         .arg(result.skipped);
    if (!result.warnings.isEmpty())
        status += tr("（%1 条安全提示）").arg(result.warnings.size());
    ui->label_status->setText(status);
    MVP_LOG_INFO(lcSourceManagerDialog) << "应用搜索源配置包" << origin
                                        << "新增" << result.added << "更新"
                                        << result.updated << "跳过" << result.skipped;
}

/// @brief 从本地 JSON 配置包导入。
void SourceManagerDialog::onImportPackage()
{
    const QString startDir = AppSettings::lastDir().isEmpty()
                                 ? QDir::homePath()
                                 : AppSettings::lastDir();
    const QString path = QFileDialog::getOpenFileName(
        this, tr("导入搜索源配置包"), startDir,
        tr("搜索源配置包 (*.json *.mvp-sources);;所有文件 (*.*)"));
    if (path.isEmpty())
        return;

    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0 || info.size() > kMaxImportBytes) {
        QMessageBox::warning(this, tr("无法导入"),
                             tr("配置文件不存在、为空或超过 8 MB。"));
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, tr("无法导入"),
                             tr("读取文件失败：%1").arg(file.errorString()));
        MVP_LOG_WARNING(lcSourceManagerDialog) << "打开配置包失败" << path
                                              << file.errorString();
        return;
    }
    const QByteArray data = file.readAll();
    file.close();

    SourcePackage package;
    QString error;
    if (!parseSourcePackage(data, &package, &error)) {
        QMessageBox::warning(this, tr("配置包无效"), error);
        MVP_LOG_WARNING(lcSourceManagerDialog) << "配置包解析失败" << path << error;
        return;
    }

    AppSettings::setLastDir(info.absolutePath());
    applyImportedSources(package.sources, package.warnings, info.fileName());
}

/// @brief 把当前草稿导出为配置包。
void SourceManagerDialog::onExportPackage()
{
    if (m_drafts.isEmpty()) {
        QMessageBox::information(this, tr("没有可导出的源"),
                                 tr("当前搜索源列表为空。"));
        return;
    }

    QMessageBox secretBox(this);
    secretBox.setWindowTitle(tr("导出搜索源"));
    secretBox.setText(tr("配置包是否包含 Cookie 和敏感请求头？"));
    secretBox.setInformativeText(
        tr("默认只导出安全字段，换机器也能直接使用。包含明文凭据后，任何拿到"
           "文件的人都能使用你的登录状态，请只在可信环境保存。"));
    auto *safeButton = secretBox.addButton(tr("仅安全字段（推荐）"),
                                           QMessageBox::AcceptRole);
    auto *plainButton = secretBox.addButton(tr("包含明文凭据"),
                                            QMessageBox::DestructiveRole);
    secretBox.addButton(tr("取消"), QMessageBox::RejectRole);
    secretBox.exec();
    bool includePlainSecrets = false;
    if (secretBox.clickedButton() == safeButton) {
        includePlainSecrets = false;
    } else if (secretBox.clickedButton() == plainButton) {
        includePlainSecrets = true;
    } else {
        return;
    }

    const QString suggested = QStringLiteral("sources-%1.json")
                                  .arg(QDateTime::currentDateTime().toString(
                                      QStringLiteral("yyyyMMdd-HHmm")));
    const QString startDir = AppSettings::lastDir().isEmpty()
                                 ? QDir::homePath()
                                 : AppSettings::lastDir();
    QString path = QFileDialog::getSaveFileName(
        this, tr("导出搜索源配置包"),
        QDir(startDir).filePath(suggested),
        tr("搜索源配置包 (*.json *.mvp-sources);;所有文件 (*.*)"));
    if (path.isEmpty())
        return;
    if (QFileInfo(path).suffix().isEmpty())
        path += QStringLiteral(".json");

    SourcePackage package;
    package.name = tr("MusicVideoPlayer 搜索源");
    package.exportedAt = QDateTime::currentDateTimeUtc();
    package.sources = m_drafts;

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, tr("导出失败"),
                             tr("无法写入文件：%1").arg(file.errorString()));
        MVP_LOG_WARNING(lcSourceManagerDialog) << "创建配置包失败" << path
                                              << file.errorString();
        return;
    }
    const QByteArray payload = serializeSourcePackage(package, includePlainSecrets);
    const qint64 written = file.write(payload);
    if (written != payload.size()) {
        // QSaveFile::write() 允许短写；不 cancel 就 commit 会把截断的
        // 配置包当成成功导出，导入端只能看到 JSON 解析失败。
        file.cancelWriting();
        QMessageBox::warning(this, tr("导出失败"),
                             tr("写入文件不完整：%1/%2 字节")
                                 .arg(written)
                                 .arg(payload.size()));
        MVP_LOG_WARNING(lcSourceManagerDialog) << "配置包写入不完整" << path
                                              << written << payload.size();
        return;
    }
    if (!file.commit()) {
        QMessageBox::warning(this, tr("导出失败"),
                             tr("保存文件失败：%1").arg(file.errorString()));
        MVP_LOG_WARNING(lcSourceManagerDialog) << "保存配置包失败" << path
                                              << file.errorString();
        return;
    }

    AppSettings::setLastDir(QFileInfo(path).absolutePath());
    ui->label_status->setText(
        tr("已导出 %1 个源到 %2。").arg(m_drafts.size()).arg(QFileInfo(path).fileName()));
    MVP_LOG_INFO(lcSourceManagerDialog) << "导出搜索源配置包" << path
                                        << m_drafts.size() << "明文凭据"
                                        << includePlainSecrets;
}

bool SourceManagerDialog::saveAll()
{
    if (m_deferCommit) {
        m_committedSources = m_drafts;
        return true;
    }
    if (m_registry == nullptr) {
        m_committedSources = m_drafts;
        return true;
    }
    if (!m_registry->replaceAll(m_drafts)) {
        MVP_LOG_WARNING(lcSourceManagerDialog) << "保存搜索源失败" << m_registry->lastError();
        QMessageBox::warning(this, tr("保存失败"), m_registry->lastError());
        return false;
    }
    m_committedSources = m_registry->sources();
    MVP_LOG_INFO(lcSourceManagerDialog) << "保存搜索源完成" << m_committedSources.size();
    return true;
}

void SourceManagerDialog::accept()
{
    MVP_LOG_INFO(lcSourceManagerDialog) << "确认源管理修改";
    if (!saveAll())
        return;
    // 延迟提交时只回传草稿，解析器配置由系统设置页确认后统一写盘；
    // 立即提交模式才在源列表保存成功后写解析器配置。
    if (!m_deferCommit)
        saveParserSettings();
    QDialog::accept();
}
