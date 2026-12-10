#include "ui/UpdateSettingsWidget.h"

#include "settings/AppSettings.h"
#include "update/UpdateCache.h"
#include "update/UpdateInstallLauncher.h"
#include "update/UpdateSession.h"
#include "util/ByteFormat.h"
#include "util/Logging.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSizePolicy>
#include <QUrl>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcUpdateSettingsWidget, "mvp.update")

namespace {

/// 版本说明放在仓库根目录的 CHANGELOG.md，发布后浏览器直接打开该文件。
const QString kVersionNotesUrl = QStringLiteral(
    "https://github.com/gong1-1989/MusicVideoPlayer/blob/master/CHANGELOG.md");

// 字节口径统一走 ByteFormat：旧实现把不足 1MB 的占用量显示成 "0 MB"，
// 与缓存中心同一数值显示 "0 B"，用户会以为是两个不同数据。
using ByteFormat::formatBytes;

QString formatRate(qint64 bytesPerSecond)
{
    if (bytesPerSecond <= 0)
        return QStringLiteral("--");
    if (bytesPerSecond < 1024)
        return QStringLiteral("%1 B/s").arg(bytesPerSecond);
    if (bytesPerSecond < 1024LL * 1024)
        return QStringLiteral("%1 KB/s").arg(bytesPerSecond / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 MB/s").arg(bytesPerSecond / (1024.0 * 1024.0), 0, 'f', 2);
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

UpdateSettingsWidget::UpdateSettingsWidget(UpdateSession *session, QWidget *parent)
    : QWidget(parent)
    , m_session(session)
{
    Q_ASSERT(m_session != nullptr);
    buildUi();
    loadValues();
    syncFromSession();

    connect(m_session->controller(), &UpdateController::stateChanged,
            this, &UpdateSettingsWidget::applyState);
    connect(m_session->controller(), &UpdateController::checkCompleted,
            this, &UpdateSettingsWidget::applyResult);
    connect(m_session, &UpdateSession::downloadStarted, this, [this] {
        m_checkButton->setEnabled(false);
        m_clearCacheButton->setEnabled(false);
        m_installButton->setVisible(false);
        m_openButton->setVisible(false);
        m_skipButton->setVisible(false);
        m_cancelButton->setVisible(true);
        m_cancelButton->setEnabled(true);
        m_progress->setRange(0, 1000);
        m_progress->setValue(0);
        m_progress->setVisible(true);
        m_status->setText(tr("正在准备下载更新包……"));
    });
    connect(m_session, &UpdateSession::downloadProgress, this,
            &UpdateSettingsWidget::updateDownloadProgress);
    connect(m_session, &UpdateSession::downloadFinished, this,
            &UpdateSettingsWidget::downloadFinished);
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
    // 换行标签保留 Preferred 横向策略时，长文本会把滚动页撑到内容宽度，
    // 而更新页关闭了横向滚动条，最终表现为文字被右侧裁掉。
    m_status->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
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
    m_packageInfo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_packageInfo->setVisible(false);
    statusLayout->addWidget(m_packageInfo);

    m_notes = new QLabel;
    m_notes->setObjectName(QStringLiteral("label_updateNotes"));
    m_notes->setWordWrap(true);
    m_notes->setTextFormat(Qt::PlainText);
    m_notes->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_notes->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_notes->setVisible(false);
    statusLayout->addWidget(m_notes);

    root->addWidget(statusCard);

    // ------------------------------------------------------------ 官方镜像卡
    QFrame *mirrorCard = createCard();
    auto *mirrorLayout = new QVBoxLayout(mirrorCard);
    applyCardLayout(mirrorLayout);

    auto *mirrorTitle = new QLabel(tr("官方下载源"));
    mirrorTitle->setObjectName(QStringLiteral("label_sectionTitle"));
    mirrorLayout->addWidget(mirrorTitle);

    m_officialSources = new QLabel;
    m_officialSources->setObjectName(QStringLiteral("label_officialSources"));
    m_officialSources->setWordWrap(true);
    m_officialSources->setTextFormat(Qt::PlainText);
    mirrorLayout->addWidget(m_officialSources);

    auto *mirrorHint = new QLabel(
        tr("下载地址来自已校验的官方更新清单；备用镜像在构建时固化，"
           "界面上不提供自定义镜像输入，避免更新链路被第三方地址改写。"));
    mirrorHint->setObjectName(QStringLiteral("label_hint"));
    mirrorHint->setWordWrap(true);
    mirrorLayout->addWidget(mirrorHint);

    root->addWidget(mirrorCard);

    // ------------------------------------------------------------ 更新缓存卡
    QFrame *cacheCard = createCard();
    auto *cacheLayout = new QVBoxLayout(cacheCard);
    applyCardLayout(cacheLayout);

    auto *cacheTitle = new QLabel(tr("更新缓存"));
    cacheTitle->setObjectName(QStringLiteral("label_sectionTitle"));
    cacheLayout->addWidget(cacheTitle);

    m_cacheInfo = new QLabel;
    m_cacheInfo->setObjectName(QStringLiteral("label_hint"));
    m_cacheInfo->setWordWrap(true);
    m_cacheInfo->setTextFormat(Qt::PlainText);
    cacheLayout->addWidget(m_cacheInfo);

    auto *cacheHint = new QLabel(
        tr("安装成功后会删除本次下载包，只保留上一版本的回退备份；"
           "旧版本包和残留 .part 会在启动时自动清理。"));
    cacheHint->setObjectName(QStringLiteral("label_hint"));
    cacheHint->setWordWrap(true);
    cacheLayout->addWidget(cacheHint);

    auto *cacheRow = new QHBoxLayout;
    cacheRow->setSpacing(8);
    m_rollbackButton = new QPushButton(tr("回退到上一版本"));
    m_rollbackButton->setObjectName(QStringLiteral("btn_rollbackUpdate"));
    cacheRow->addWidget(m_rollbackButton);
    connect(m_rollbackButton, &QPushButton::clicked, this,
            &UpdateSettingsWidget::rollbackToPreviousVersion);
    m_clearCacheButton = new QPushButton(tr("清理更新缓存"));
    m_clearCacheButton->setObjectName(QStringLiteral("btn_clearUpdateCache"));
    cacheRow->addWidget(m_clearCacheButton);
    cacheRow->addStretch(1);
    cacheLayout->addLayout(cacheRow);

    root->addWidget(cacheCard);
    root->addStretch(1);

    connect(m_checkButton, &QPushButton::clicked, this, &UpdateSettingsWidget::startCheck);
    connect(m_versionNotesButton, &QPushButton::clicked,
            this, &UpdateSettingsWidget::openVersionNotes);
    connect(m_installButton, &QPushButton::clicked, this, &UpdateSettingsWidget::beginInstall);
    connect(m_cancelButton, &QPushButton::clicked, this, &UpdateSettingsWidget::cancelInstall);
    connect(m_openButton, &QPushButton::clicked, this, &UpdateSettingsWidget::openReleasePage);
    connect(m_skipButton, &QPushButton::clicked, this, &UpdateSettingsWidget::skipCurrentVersion);
    connect(m_clearCacheButton, &QPushButton::clicked, this,
            &UpdateSettingsWidget::clearUpdateCache);
}

void UpdateSettingsWidget::loadValues()
{
    const QString version = QCoreApplication::applicationVersion();
    m_currentVersion->setText(tr("当前版本：%1").arg(
        version.isEmpty() ? tr("未知") : version));
    m_autoCheck->setChecked(AppSettings::updateAutoCheck());

    QStringList official = AppSettings::updateOfficialManifestUrls();
    m_officialSources->setText(
        official.isEmpty()
            ? tr("官方清单源（只读）：未配置。")
            : tr("官方清单源（只读）：%1 个，地址由程序内部维护，不在界面展示。")
                  .arg(official.size()));

    m_status->setText(tr("尚未检查更新。"));
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    m_installButton->setVisible(false);
    m_cancelButton->setVisible(false);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_packageInfo->setVisible(false);
    m_notes->setVisible(false);
    refreshCacheInfo();
}

void UpdateSettingsWidget::save()
{
    AppSettings::setUpdateAutoCheck(m_autoCheck->isChecked());
}

void UpdateSettingsWidget::startCheck()
{
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "用户手动检查更新";
    m_installButton->setVisible(false);
    m_cancelButton->setVisible(false);
    m_openButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_packageInfo->setVisible(false);
    m_notes->setVisible(false);
    m_progress->setRange(0, 0);
    m_session->checkNow(false);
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
        m_clearCacheButton->setEnabled(true);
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
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "更新检查失败" << error;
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
        MVP_LOG_INFO(lcUpdateSettingsWidget) << "当前已是最新版本"
                                             << (version.isEmpty() ? QStringLiteral("未知")
                                                                   : version);
        m_status->setText(tr("已是最新版本：%1").arg(
            version.isEmpty() ? tr("未知") : version));
        m_packageInfo->setVisible(false);
        m_notes->setVisible(false);
        m_installButton->setVisible(false);
        m_openButton->setVisible(false);
        m_skipButton->setVisible(false);
        return;
    }

    const UpdateManifest manifest = m_session->controller()->lastManifest();
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "界面展示新版本" << manifest.version
                                         << manifest.package.size;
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
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "用户开始下载更新包";
    QString error;
    if (m_session->startDownload(&error))
        return;

    MVP_LOG_WARNING(lcUpdateSettingsWidget) << "更新包下载启动失败" << error;
    QMessageBox::warning(this, tr("无法安装"), error);
}

void UpdateSettingsWidget::cancelInstall()
{
    if (!m_session->isDownloading())
        return;
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "用户取消更新包下载";
    m_cancelButton->setEnabled(false);
    m_status->setText(tr("正在取消下载……"));
    m_session->cancelDownload();
}

void UpdateSettingsWidget::updateDownloadProgress(qint64 received, qint64 total,
                                                 qint64 bytesPerSecond)
{
    showDownloadProgress(received, total, bytesPerSecond);
}

void UpdateSettingsWidget::showDownloadProgress(qint64 received, qint64 total,
                                               qint64 bytesPerSecond)
{
    if (total <= 0) {
        m_progress->setRange(0, 0);
        m_status->setText(tr("正在下载更新包：%1 · %2")
                              .arg(formatBytes(received), formatRate(bytesPerSecond)));
        return;
    }
    const int value = static_cast<int>((received * 1000) / total);
    m_progress->setRange(0, 1000);
    m_progress->setValue(qBound(0, value, 1000));
    m_status->setText(tr("正在下载更新包：%1%（%2 / %3） · %4")
                          .arg(value / 10)
                          .arg(formatBytes(received), formatBytes(total),
                               formatRate(bytesPerSecond)));
}

void UpdateSettingsWidget::downloadFinished(bool success, const QString &path,
                                            const QString &error)
{
    Q_UNUSED(path)
    m_cancelButton->setVisible(false);
    m_progress->setRange(0, 0);
    m_progress->setVisible(false);
    m_checkButton->setEnabled(true);
    // 下载成功即将启动更新助手，此时不能清包；失败才允许手动清理。
    m_clearCacheButton->setEnabled(false);

    if (!success) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "更新包下载失败" << error;
        m_status->setText(tr("下载失败：%1").arg(error));
        m_clearCacheButton->setEnabled(true);
        m_installButton->setVisible(true);
        m_openButton->setVisible(true);
        return;
    }

    // 启动更新助手和退出主程序都在 UpdateSession 里完成；这里只更新可见状态。
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "更新包下载完成，准备启动更新助手";
    m_status->setText(tr("下载完成，正在启动更新助手……"));
    m_installButton->setVisible(false);
    m_openButton->setVisible(false);
}

/// @brief 会话里可能已有正在进行的下载或已有的检查结果，打开设置页时先同步过来。
void UpdateSettingsWidget::syncFromSession()
{
    if (m_session->isDownloading()) {
        qint64 received = 0;
        qint64 total = 0;
        qint64 rate = 0;
        m_session->lastDownloadProgress(&received, &total, &rate);

        m_checkButton->setEnabled(false);
        m_installButton->setVisible(false);
        m_openButton->setVisible(false);
        m_skipButton->setVisible(false);
        m_cancelButton->setVisible(true);
        m_clearCacheButton->setEnabled(false);
        m_cancelButton->setEnabled(true);
        m_progress->setRange(0, 1000);
        m_progress->setVisible(true);
        showDownloadProgress(received, total, rate);
        return;
    }

    // 会话里的检查结果还在：恢复结果区，避免重开设置页看起来像没检查过。
    const UpdateController::State state = m_session->controller()->state();
    applyState(state);
    if (state == UpdateController::State::UpdateAvailable) {
        const UpdateManifest manifest = m_session->controller()->lastManifest();
        if (!manifest.version.isEmpty())
            applyResult(true, QString());
    }
}

void UpdateSettingsWidget::openReleasePage()
{
    const UpdateManifest manifest = m_session->controller()->lastManifest();
    if (!manifest.package.url.isValid()) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "更新清单没有可用的安装包地址";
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
    const UpdateManifest manifest = m_session->controller()->lastManifest();
    if (manifest.version.isEmpty())
        return;
    AppSettings::setUpdateSkippedVersion(manifest.version);
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "用户跳过版本" << manifest.version;
    m_status->setText(tr("已跳过版本 %1；自动检查不再提示该版本。")
                          .arg(manifest.version));
    m_skipButton->setVisible(false);
}

void UpdateSettingsWidget::refreshCacheInfo()
{
    if (!m_cacheInfo)
        return;
    m_cacheInfo->setText(tr("当前更新缓存占用：%1").arg(formatBytes(UpdateCache::bytes())));
    if (!m_rollbackButton)
        return;
    const QString backupVersion = UpdateCache::latestBackupVersion();
    // 按钮始终保持可点：点下去必须有弹窗说明“有没有可回退版本、为什么不能退”，
    // 静默置灰会让用户以为按钮坏了。真正的拒绝理由在槽里逐条弹窗。
    m_rollbackButton->setEnabled(true);
    m_rollbackButton->setToolTip(
        backupVersion.isEmpty()
            ? tr("没有可回退的上一版本：更新成功后才会保留一份备份。")
            : tr("把程序文件回退到 %1，回退完成后程序会自动重启。").arg(backupVersion));
}

/// @brief 用安装时保留的备份回退到上一版本。
/// @note 只替换程序文件，Data 目录（播放列表、设置、缓存）原地保留；下载中或
///       上次更新未收尾时拒绝，避免两份助手同时替换同一批文件。
void UpdateSettingsWidget::rollbackToPreviousVersion()
{
    const QString backupVersion = UpdateCache::latestBackupVersion();
    if (backupVersion.isEmpty()) {
        QMessageBox::information(
            this, tr("没有可回退的版本"),
            tr("只有成功更新之后才会保留一份上一版本的备份。"));
        return;
    }
    if (m_session->isDownloading()) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "下载进行中，拒绝回退";
        QMessageBox::warning(this, tr("正在下载"),
                             tr("更新包正在下载，完成或取消后再回退。"));
        return;
    }
    if (UpdateCache::hasInterruptedUpdate()) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "存在未完成更新，拒绝回退";
        QMessageBox::warning(
            this, tr("存在未完成更新"),
            tr("上次更新尚未收尾，请先重启程序完成恢复，再回退到上一版本。"));
        return;
    }
    if (!UpdateInstallLauncher::updaterAvailable()) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "程序目录缺少更新助手，无法回退";
        QMessageBox::warning(
            this, tr("无法回退"),
            tr("程序目录缺少 mvp_updater.exe，请下载完整发布包后覆盖安装。"));
        return;
    }

    // 二次确认：必须写清“这份备份会被消费、回退后不能一键切回来”，
    // 默认按钮放在“取消”上，避免误点直接退出主程序去替换文件。
    QMessageBox confirm(QMessageBox::Question, tr("回退到上一版本"),
                        tr("将把程序文件回退到 %1，完成后程序会自动重启。\n\n"
                           "回退用的这份备份会被删除，之后无法直接切回当前版本，"
                           "需要再下载一次更新包才能升回来。\n"
                           "播放列表、设置和 Data 目录不受影响。\n\n确定要回退吗？")
                            .arg(backupVersion),
                        QMessageBox::NoButton, this);
    // 用 addButton 而不是 setButtonText：后者在 Qt 6 已废弃，会被 -Wdeprecated 抓。
    QAbstractButton *rollbackButton =
        confirm.addButton(tr("回退"), QMessageBox::AcceptRole);
    QAbstractButton *cancelButton =
        confirm.addButton(tr("取消"), QMessageBox::RejectRole);
    confirm.setDefaultButton(qobject_cast<QPushButton *>(cancelButton));
    confirm.setEscapeButton(cancelButton);
    confirm.exec();
    if (confirm.clickedButton() != rollbackButton)
        return;

    QString launchError;
    if (!UpdateInstallLauncher::launchRollback(&launchError)) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "回退助手启动失败" << launchError;
        QMessageBox::warning(this, tr("无法回退"), launchError);
        return;
    }
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "回退助手已启动，准备退出主程序" << backupVersion;
    QCoreApplication::quit();
}

void UpdateSettingsWidget::clearUpdateCache()
{
    if (m_session->isDownloading()) {
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "下载进行中，拒绝清理更新缓存";
        QMessageBox::warning(this, tr("正在下载"),
                             tr("更新包正在下载，完成或取消后再清理缓存。"));
        return;
    }
    if (UpdateCache::hasInterruptedUpdate()) {
        // 与 UpdateCache::clearAll() 的守卫保持一致，先给用户解释原因，
        // 而不是让 clearAll 静默返回 0 后弹“已释放 0 B”。
        MVP_LOG_WARNING(lcUpdateSettingsWidget) << "存在未完成更新，拒绝清理更新缓存";
        QMessageBox::warning(
            this, tr("存在未完成更新"),
            tr("上次更新尚未收尾，回退备份和任务文件需要保留。"
               "请先重启程序完成恢复，再清理更新缓存。"));
        return;
    }

    const qint64 occupied = UpdateCache::bytes();
    if (occupied <= 0) {
        refreshCacheInfo();
        return;
    }

    const auto answer = QMessageBox::question(
        this, tr("清理更新缓存"),
        tr("将删除已下载的更新包、旧版本目录和回退备份，释放约 %1。\n"
           "不会影响正在进行的更新任务和当前程序。是否继续？")
            .arg(formatBytes(occupied)));
    if (answer != QMessageBox::Yes)
        return;

    const qint64 released = UpdateCache::clearAll();
    MVP_LOG_INFO(lcUpdateSettingsWidget) << "清理更新缓存" << occupied << "释放" << released;
    refreshCacheInfo();
    QMessageBox::information(
        this, tr("清理完成"),
        tr("已释放 %1，当前更新缓存占用：%2")
            .arg(formatBytes(released), formatBytes(UpdateCache::bytes())));
}

