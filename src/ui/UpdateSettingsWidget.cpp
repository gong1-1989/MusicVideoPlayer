#include "ui/UpdateSettingsWidget.h"

#include "net/HttpClient.h"
#include "settings/AppSettings.h"
#include "update/UpdateDownloader.h"
#include "update/UpdateInstallLauncher.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

namespace {

/// 版本说明放在仓库根目录的 CHANGELOG.md，发布后浏览器直接打开该文件。
const QString kVersionNotesUrl = QStringLiteral(
    "https://github.com/gong1-1989/MusicVideoPlayer/blob/master/CHANGELOG.md");

QString formatBytes(qint64 bytes)
{
    if (bytes <= 0)
        return QStringLiteral("0 MB");
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb >= 1024.0)
        return QStringLiteral("%1 GB").arg(QString::number(mb / 1024.0, 'f', 2));
    return QStringLiteral("%1 MB").arg(QString::number(mb, 'f', mb >= 100.0 ? 0 : 1));
}

QFrame *createCard()
{
    auto *card = new QFrame;
    card->setObjectName(QStringLiteral("settingsCard"));
    card->setFrameShape(QFrame::NoFrame);
    card->setAttribute(Qt::WA_StyledBackground, true);
    return card;
}

void applyCardLayout(QVBoxLayout *layout)
{
    layout->setContentsMargins(18, 14, 18, 14);
    layout->setSpacing(10);
}

} // namespace

UpdateSettingsWidget::UpdateSettingsWidget(HttpClient *http, QWidget *parent)
    : QWidget(parent)
    , m_http(http)
    , m_controller(new UpdateController(http, this))
{
    buildUi();
    loadValues();

    connect(m_controller, &UpdateController::stateChanged,
            this, &UpdateSettingsWidget::applyState);
    connect(m_controller, &UpdateController::checkCompleted,
            this, &UpdateSettingsWidget::applyResult);
}

void UpdateSettingsWidget::buildUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(4, 4, 4, 4);
    root->setSpacing(12);

    // ------------------------------------------------------------ 状态卡
    QFrame *statusCard = createCard();
    auto *statusLayout = new QVBoxLayout(statusCard);
    applyCardLayout(statusLayout);

    auto *title = new QLabel(tr("软件更新"));
    title->setObjectName(QStringLiteral("label_sectionTitle"));
    statusLayout->addWidget(title);

    m_currentVersion = new QLabel;
    m_currentVersion->setObjectName(QStringLiteral("label_updateCurrent"));
    m_currentVersion->setTextFormat(Qt::PlainText);
    statusLayout->addWidget(m_currentVersion);

    m_autoCheck = new QCheckBox(tr("启动时自动检查更新"));
    m_autoCheck->setObjectName(QStringLiteral("checkbox_updateAutoCheck"));
    statusLayout->addWidget(m_autoCheck);

    m_status = new QLabel;
    m_status->setObjectName(QStringLiteral("label_hint"));
    m_status->setWordWrap(true);
    m_status->setTextFormat(Qt::PlainText);
    statusLayout->addWidget(m_status);

    m_progress = new QProgressBar;
    m_progress->setTextVisible(false);
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    statusLayout->addWidget(m_progress);

    auto *actionRow = new QHBoxLayout;
    actionRow->setSpacing(8);
    m_checkButton = new QPushButton(tr("检查更新"));
    m_checkButton->setObjectName(QStringLiteral("btn_checkUpdate"));
    // 版本说明入口放在检查更新右侧，不参与更新状态机，始终可点。
    m_versionNotesButton = new QPushButton(tr("版本说明"));
    m_versionNotesButton->setObjectName(QStringLiteral("btn_versionNotes"));
    m_versionNotesButton->setToolTip(tr("在浏览器中打开版本迭代说明（CHANGELOG）"));
    m_installButton = new QPushButton(tr("下载并安装"));
    m_installButton->setObjectName(QStringLiteral("btn_installUpdate"));
    m_cancelButton = new QPushButton(tr("取消下载"));
    m_cancelButton->setObjectName(QStringLiteral("btn_cancelUpdate"));
    m_openButton = new QPushButton(tr("打开下载页"));
    m_skipButton = new QPushButton(tr("跳过此版本"));
    m_installButton->setVisible(false);
    m_cancelButton->setVisible(false);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    actionRow->addWidget(m_checkButton);
    actionRow->addWidget(m_versionNotesButton);
    actionRow->addWidget(m_installButton);
    actionRow->addWidget(m_cancelButton);
    actionRow->addWidget(m_openButton);
    actionRow->addWidget(m_skipButton);
    actionRow->addStretch(1);
    statusLayout->addLayout(actionRow);

    m_packageInfo = new QLabel;
    m_packageInfo->setObjectName(QStringLiteral("label_hint"));
    m_packageInfo->setWordWrap(true);
    m_packageInfo->setTextFormat(Qt::PlainText);
    m_packageInfo->setVisible(false);
    statusLayout->addWidget(m_packageInfo);

    m_notes = new QLabel;
    m_notes->setWordWrap(true);
    m_notes->setTextFormat(Qt::PlainText);
    m_notes->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_notes->setVisible(false);
    statusLayout->addWidget(m_notes);

    root->addWidget(statusCard);

    // ------------------------------------------------------------ 镜像卡
    QFrame *mirrorCard = createCard();
    auto *mirrorLayout = new QVBoxLayout(mirrorCard);
    applyCardLayout(mirrorLayout);

    auto *mirrorTitle = new QLabel(tr("下载镜像"));
    mirrorTitle->setObjectName(QStringLiteral("label_sectionTitle"));
    mirrorLayout->addWidget(mirrorTitle);

    m_officialSources = new QLabel;
    m_officialSources->setObjectName(QStringLiteral("label_hint"));
    m_officialSources->setWordWrap(true);
    m_officialSources->setTextFormat(Qt::PlainText);
    mirrorLayout->addWidget(m_officialSources);

    auto *mirrorHint = new QLabel(
        tr("自定义镜像只用于加速安装包下载，必须复用官方清单中的版本号和 SHA-256，"
           "不能替代官方清单决定是否有新版本。若要让自有对象存储在 GitHub 不可达时"
           "也能提供清单，需要把地址固化到构建配置 MVP_UPDATE_OFFICIAL_MIRROR_URL。"));
    mirrorHint->setObjectName(QStringLiteral("label_hint"));
    mirrorHint->setWordWrap(true);
    mirrorLayout->addWidget(mirrorHint);

    m_mirrorList = new QListWidget;
    m_mirrorList->setObjectName(QStringLiteral("list_updateMirrors"));
    m_mirrorList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_mirrorList->setMinimumHeight(84);
    m_mirrorList->setToolTip(tr("这些地址只作为安装包下载镜像，不参与版本判断。"));
    mirrorLayout->addWidget(m_mirrorList);

    auto *editRow = new QHBoxLayout;
    editRow->setSpacing(8);
    m_mirrorEdit = new QLineEdit;
    m_mirrorEdit->setObjectName(QStringLiteral("edit_updateMirror"));
    m_mirrorEdit->setPlaceholderText(
        tr("https://对象存储域名/路径/latest.json 或目录地址"));
    m_mirrorEdit->setClearButtonEnabled(true);
    m_addMirrorButton = new QPushButton(tr("添加"));
    editRow->addWidget(m_mirrorEdit, 1);
    editRow->addWidget(m_addMirrorButton);
    mirrorLayout->addLayout(editRow);

    auto *buttonRow = new QHBoxLayout;
    buttonRow->setSpacing(8);
    m_removeMirrorButton = new QPushButton(tr("删除选中"));
    m_clearMirrorsButton = new QPushButton(tr("清空自定义"));
    buttonRow->addWidget(m_removeMirrorButton);
    buttonRow->addWidget(m_clearMirrorsButton);
    buttonRow->addStretch(1);
    mirrorLayout->addLayout(buttonRow);

    root->addWidget(mirrorCard);
    root->addStretch(1);

    connect(m_checkButton, &QPushButton::clicked, this, &UpdateSettingsWidget::startCheck);
    connect(m_versionNotesButton, &QPushButton::clicked,
            this, &UpdateSettingsWidget::openVersionNotes);
    connect(m_installButton, &QPushButton::clicked, this, &UpdateSettingsWidget::beginInstall);
    connect(m_cancelButton, &QPushButton::clicked, this, &UpdateSettingsWidget::cancelInstall);
    connect(m_openButton, &QPushButton::clicked, this, &UpdateSettingsWidget::openReleasePage);
    connect(m_skipButton, &QPushButton::clicked, this, &UpdateSettingsWidget::skipCurrentVersion);
    connect(m_addMirrorButton, &QPushButton::clicked,
            this, &UpdateSettingsWidget::addMirrorFromEditor);
    connect(m_mirrorEdit, &QLineEdit::returnPressed,
            this, &UpdateSettingsWidget::addMirrorFromEditor);
    connect(m_removeMirrorButton, &QPushButton::clicked,
            this, &UpdateSettingsWidget::removeSelectedMirror);
    connect(m_clearMirrorsButton, &QPushButton::clicked,
            this, &UpdateSettingsWidget::clearMirrors);
}

void UpdateSettingsWidget::loadValues()
{
    const QString version = QCoreApplication::applicationVersion();
    m_currentVersion->setText(tr("当前版本：%1").arg(
        version.isEmpty() ? tr("未知") : version));
    m_autoCheck->setChecked(AppSettings::updateAutoCheck());

    QStringList official = AppSettings::updateOfficialManifestUrls();
    m_officialSources->setText(
        tr("官方清单源（只读）：\n%1").arg(official.join(QStringLiteral("\n"))));

    m_mirrorList->clear();
    for (const QString &url : AppSettings::updateMirrorManifestUrls())
        m_mirrorList->addItem(url);

    m_status->setText(tr("尚未检查更新。"));
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    m_installButton->setVisible(false);
    m_cancelButton->setVisible(false);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_packageInfo->setVisible(false);
    m_notes->setVisible(false);
}

QString UpdateSettingsWidget::normalizeManifestUrl(const QString &text, QString *error) const
{
    if (error != nullptr)
        error->clear();

    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
        if (error != nullptr)
            *error = tr("请输入镜像地址。");
        return QString();
    }

    QUrl url(trimmed);
    if (!url.isValid() || url.scheme().compare(QStringLiteral("https"),
                                              Qt::CaseInsensitive) != 0
        || url.host().isEmpty()) {
        if (error != nullptr)
            *error = tr("镜像地址必须是合法的 HTTPS 绝对地址。");
        return QString();
    }
    url.setFragment(QString());

    QString path = url.path();
    if (path.isEmpty())
        path = QStringLiteral("/latest.json");
    else if (path.endsWith(QLatin1Char('/')))
        path += QStringLiteral("latest.json");
    else if (!path.endsWith(QStringLiteral(".json"), Qt::CaseInsensitive))
        path += QStringLiteral("/latest.json");
    url.setPath(path);
    return url.toString(QUrl::FullyEncoded);
}

bool UpdateSettingsWidget::addMirrorFromEditor()
{
    QString error;
    const QString url = normalizeManifestUrl(m_mirrorEdit->text(), &error);
    if (url.isEmpty()) {
        QMessageBox::warning(this, tr("镜像地址无效"), error);
        return false;
    }

    for (int i = 0; i < m_mirrorList->count(); ++i) {
        if (m_mirrorList->item(i)->text() == url) {
            m_mirrorEdit->clear();
            m_mirrorList->setCurrentRow(i);
            return true;
        }
    }

    m_mirrorList->addItem(url);
    m_mirrorEdit->clear();
    return true;
}

void UpdateSettingsWidget::removeSelectedMirror()
{
    QListWidgetItem *item = m_mirrorList->currentItem();
    if (item == nullptr) {
        QMessageBox::information(this, tr("未选择镜像"),
                                 tr("请先在列表中选择要删除的镜像。"));
        return;
    }
    delete m_mirrorList->takeItem(m_mirrorList->row(item));
}

void UpdateSettingsWidget::clearMirrors()
{
    if (m_mirrorList->count() == 0)
        return;
    const QMessageBox::StandardButton answer = QMessageBox::question(
        this, tr("清空自定义镜像"),
        tr("将删除全部自定义镜像地址，官方清单源不受影响。是否继续？"),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer == QMessageBox::Yes)
        m_mirrorList->clear();
}

QStringList UpdateSettingsWidget::mirrorUrls() const
{
    QStringList urls;
    for (int i = 0; i < m_mirrorList->count(); ++i) {
        const QString text = m_mirrorList->item(i)->text().trimmed();
        if (!text.isEmpty() && !urls.contains(text))
            urls.append(text);
    }
    return urls;
}

void UpdateSettingsWidget::save()
{
    AppSettings::setUpdateAutoCheck(m_autoCheck->isChecked());
    AppSettings::setUpdateMirrorManifestUrls(mirrorUrls());
}

void UpdateSettingsWidget::startCheck()
{
    if (!m_mirrorEdit->text().trimmed().isEmpty() && !addMirrorFromEditor())
        return;

    m_installButton->setVisible(false);
    m_cancelButton->setVisible(false);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_packageInfo->setVisible(false);
    m_notes->setVisible(false);
    m_progress->setRange(0, 0);
    m_controller->checkNow(false);
}

void UpdateSettingsWidget::applyState(UpdateController::State state)
{
    switch (state) {
    case UpdateController::State::Checking:
        m_checkButton->setEnabled(false);
        m_installButton->setVisible(false);
        m_cancelButton->setVisible(false);
        m_progress->setRange(0, 0);
        m_progress->setVisible(true);
        m_status->setText(tr("正在检查更新……"));
        break;
    case UpdateController::State::Idle:
    case UpdateController::State::UpToDate:
    case UpdateController::State::UpdateAvailable:
    case UpdateController::State::Failed:
        m_checkButton->setEnabled(true);
        m_progress->setRange(0, 0);
        m_progress->setVisible(false);
        break;
    }
}

void UpdateSettingsWidget::applyResult(bool updateAvailable, const QString &error)
{
    m_cancelButton->setVisible(false);
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    if (!error.isEmpty()) {
        m_status->setText(tr("检查失败：%1").arg(error));
        m_packageInfo->setVisible(false);
        m_notes->setVisible(false);
        m_installButton->setVisible(false);
        m_openButton->setVisible(false);
        m_skipButton->setVisible(false);
        return;
    }

    if (!updateAvailable) {
        const QString version = QCoreApplication::applicationVersion();
        m_status->setText(tr("已是最新版本：%1").arg(
            version.isEmpty() ? tr("未知") : version));
        m_packageInfo->setVisible(false);
        m_notes->setVisible(false);
        m_installButton->setVisible(false);
        m_openButton->setVisible(false);
        m_skipButton->setVisible(false);
        return;
    }

    const UpdateManifest manifest = m_controller->lastManifest();
    m_status->setText(tr("发现新版本：%1").arg(manifest.version));
    m_packageInfo->setText(
        tr("安装包：%1（解压后约 %2）")
            .arg(formatBytes(manifest.package.size),
                 formatBytes(manifest.package.installSize)));
    m_packageInfo->setVisible(true);

    if (!manifest.notes.isEmpty()) {
        m_notes->setText(tr("更新说明：\n%1").arg(manifest.notes));
        m_notes->setVisible(true);
    } else {
        m_notes->setVisible(false);
    }

    m_installButton->setVisible(true);
    m_openButton->setVisible(true);
    m_skipButton->setVisible(true);
}

void UpdateSettingsWidget::beginInstall()
{
    if (m_downloader != nullptr)
        return;

    const UpdateManifest manifest = m_controller->lastManifest();
    if (manifest.version.isEmpty() || manifest.package.sha256.isEmpty()) {
        QMessageBox::warning(this, tr("无法安装"), tr("没有可用的更新清单。"));
        return;
    }
    if (!UpdateInstallLauncher::updaterAvailable()) {
        QMessageBox::warning(
            this, tr("无法自动安装"),
            tr("程序目录缺少 mvp_updater.exe。请下载完整发布包后覆盖安装。"));
        return;
    }

    m_downloader = new UpdateDownloader(m_http, this);
    connect(m_downloader, &UpdateDownloader::progress, this,
            &UpdateSettingsWidget::updateDownloadProgress);
    connect(m_downloader, &UpdateDownloader::finished, this,
            &UpdateSettingsWidget::downloadFinished);

    m_checkButton->setEnabled(false);
    m_installButton->setVisible(false);
    m_cancelButton->setVisible(true);
    m_cancelButton->setEnabled(true);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_progress->setRange(0, 1000);
    m_progress->setValue(0);
    m_progress->setVisible(true);
    m_status->setText(tr("正在准备下载更新包……"));

    m_downloader->start(manifest, AppSettings::updateMirrorManifestUrls());
}

void UpdateSettingsWidget::cancelInstall()
{
    if (m_downloader == nullptr)
        return;
    m_cancelButton->setEnabled(false);
    m_status->setText(tr("正在取消下载……"));
    m_downloader->cancel();
}

void UpdateSettingsWidget::updateDownloadProgress(qint64 received, qint64 total)
{
    if (total <= 0) {
        m_progress->setRange(0, 0);
        m_status->setText(tr("正在下载更新包：%1").arg(formatBytes(received)));
        return;
    }
    const int value = static_cast<int>((received * 1000) / total);
    m_progress->setRange(0, 1000);
    m_progress->setValue(qBound(0, value, 1000));
    m_status->setText(tr("正在下载更新包：%1%（%2 / %3）")
                          .arg(value / 10)
                          .arg(formatBytes(received), formatBytes(total)));
}

void UpdateSettingsWidget::downloadFinished(bool success, const QString &path,
                                            const QString &error)
{
    if (m_downloader != nullptr) {
        m_downloader->deleteLater();
        m_downloader = nullptr;
    }

    m_cancelButton->setVisible(false);
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    m_checkButton->setEnabled(true);

    if (!success) {
        m_status->setText(tr("下载失败：%1").arg(error));
        m_installButton->setVisible(true);
        m_openButton->setVisible(true);
        return;
    }

    m_status->setText(tr("下载完成，正在启动更新助手……"));
    QString launchError;
    if (!UpdateInstallLauncher::launch(m_controller->lastManifest(), path,
                                       &launchError)) {
        m_status->setText(tr("无法启动更新助手：%1").arg(launchError));
        m_installButton->setVisible(true);
        m_openButton->setVisible(true);
        return;
    }
    QCoreApplication::quit();
}

void UpdateSettingsWidget::openReleasePage()
{
    const UpdateManifest manifest = m_controller->lastManifest();
    if (!manifest.package.url.isValid()) {
        QMessageBox::warning(this, tr("无法打开"),
                             tr("更新清单里没有可用的安装包地址。"));
        return;
    }
    QDesktopServices::openUrl(manifest.package.url);
}

/// @brief 打开浏览器显示 CHANGELOG.md 中的版本迭代说明。
/// @note 不依赖当前是否检查到新版本，旧版本用户也能查看历史说明。
void UpdateSettingsWidget::openVersionNotes()
{
    if (!QDesktopServices::openUrl(QUrl(kVersionNotesUrl))) {
        QMessageBox::warning(this, tr("无法打开版本说明"),
                             tr("系统没有可用的浏览器，请手动访问：\n%1")
                                 .arg(kVersionNotesUrl));
    }
}

void UpdateSettingsWidget::skipCurrentVersion()
{
    const UpdateManifest manifest = m_controller->lastManifest();
    if (manifest.version.isEmpty())
        return;
    AppSettings::setUpdateSkippedVersion(manifest.version);
    m_status->setText(tr("已跳过版本 %1；自动检查不再提示该版本。")
                          .arg(manifest.version));
    m_skipButton->setVisible(false);
}
