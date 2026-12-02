/// @file SourceSubscriptionDialog.cpp
/// @brief 管理搜索源配置包订阅地址并顺序拉取。
#include "ui/SourceSubscriptionDialog.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "net/SourcePackage.h"
#include "settings/AppSettings.h"
#include "ui/ThemeManager.h"
#include "util/Logging.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

Q_LOGGING_CATEGORY(lcSourceSubscriptionDialog, "mvp.ui.sources")

/// @brief 创建订阅管理窗口；地址列表来自 AppSettings，取回源只留在内存。
SourceSubscriptionDialog::SourceSubscriptionDialog(HttpClient *http, QWidget *parent)
    : QDialog(parent)
    , m_http(http)
{
    MVP_LOG_INFO(lcSourceSubscriptionDialog) << "打开搜索源订阅管理，网络可用"
                                            << (http != nullptr);
    setObjectName(QStringLiteral("SourceSubscriptionDialog"));
    setWindowTitle(tr("搜索源订阅"));
    setModal(true);
    resize(640, 460);
    setMaximumSize(760, 620);

    m_urls = AppSettings::sourceSubscriptions();
    bindUi();
    reloadList();
    ThemeManager::instance().applyWindowChrome(this);
}

SourceSubscriptionDialog::~SourceSubscriptionDialog() = default;

void SourceSubscriptionDialog::bindUi()
{
    auto *root = new QVBoxLayout(this);

    auto *hint = new QLabel(
        tr("订阅地址应返回本程序导出的搜索源配置包。订阅包里的 Cookie、敏感请求头会"
           "被移除，外部解析器源会保持停用，确认后才写入源列表。"), this);
    hint->setWordWrap(true);
    root->addWidget(hint);

    m_list = new QListWidget(this);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    root->addWidget(m_list, 1);

    auto *row = new QHBoxLayout();
    m_urlEdit = new QLineEdit(this);
    m_urlEdit->setPlaceholderText(tr("https://example.com/sources.json"));
    m_urlEdit->setClearButtonEnabled(true);
    m_btnAdd = new QPushButton(tr("添加"), this);
    m_btnRemove = new QPushButton(tr("移除"), this);
    row->addWidget(m_urlEdit, 1);
    row->addWidget(m_btnAdd);
    row->addWidget(m_btnRemove);
    root->addLayout(row);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setObjectName(QStringLiteral("label_hint"));
    root->addWidget(m_status);

    auto *buttons = new QHBoxLayout();
    m_btnRefresh = new QPushButton(tr("刷新全部"), this);
    m_btnApply = new QPushButton(tr("应用到源列表"), this);
    m_btnApply->setObjectName(QStringLiteral("btn_applyPrimary"));
    auto *close = new QPushButton(tr("关闭"), this);
    buttons->addWidget(m_btnRefresh);
    buttons->addStretch(1);
    buttons->addWidget(close);
    buttons->addWidget(m_btnApply);
    root->addLayout(buttons);

    m_btnApply->setEnabled(false);
    connect(m_btnAdd, &QPushButton::clicked, this,
            &SourceSubscriptionDialog::addSubscription);
    connect(m_urlEdit, &QLineEdit::returnPressed, this,
            &SourceSubscriptionDialog::addSubscription);
    connect(m_btnRemove, &QPushButton::clicked, this,
            &SourceSubscriptionDialog::removeSubscription);
    connect(m_btnRefresh, &QPushButton::clicked, this,
            &SourceSubscriptionDialog::refreshAll);
    connect(m_btnApply, &QPushButton::clicked, this, &SourceSubscriptionDialog::accept);
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    connect(m_list, &QListWidget::currentRowChanged, this, [this](int row) {
        m_btnRemove->setEnabled(!m_busy && row >= 0);
    });

    m_status->setText(tr("尚未刷新订阅。添加地址后点“刷新全部”。"));
}

void SourceSubscriptionDialog::reloadList()
{
    m_list->clear();
    m_list->addItems(m_urls);
    if (!m_urls.isEmpty())
        m_list->setCurrentRow(0);
    m_btnRemove->setEnabled(!m_busy && m_list->currentRow() >= 0);
}

void SourceSubscriptionDialog::addSubscription()
{
    if (m_busy)
        return;
    const QString text = m_urlEdit->text().trimmed();
    if (text.isEmpty())
        return;
    const QUrl url(text);
    if (!url.isValid() || url.host().isEmpty()
        || (url.scheme() != QLatin1String("http")
            && url.scheme() != QLatin1String("https"))) {
        QMessageBox::warning(this, tr("地址无效"),
                             tr("订阅地址必须是完整的 http/https URL。"));
        return;
    }
    if (m_urls.contains(text)) {
        QMessageBox::information(this, tr("地址已存在"),
                                 tr("这个订阅地址已经在列表里。"));
        return;
    }
    m_urls.append(text);
    AppSettings::setSourceSubscriptions(m_urls);
    m_urlEdit->clear();
    reloadList();
    markResultsStale();
    m_list->setCurrentRow(m_urls.size() - 1);
    m_status->setText(tr("已添加订阅地址，刷新后生效。"));
    MVP_LOG_INFO(lcSourceSubscriptionDialog) << "添加订阅地址" << url.host();
}

void SourceSubscriptionDialog::removeSubscription()
{
    if (m_busy)
        return;
    const int row = m_list->currentRow();
    if (row < 0 || row >= m_urls.size())
        return;
    const QUrl url(m_urls.at(row));
    if (QMessageBox::question(this, tr("移除订阅"),
                              tr("确定移除订阅“%1”吗？").arg(url.host()),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes) {
        return;
    }
    m_urls.removeAt(row);
    AppSettings::setSourceSubscriptions(m_urls);
    reloadList();
    markResultsStale();
    m_status->setText(tr("已移除订阅地址。"));
    MVP_LOG_INFO(lcSourceSubscriptionDialog) << "移除订阅地址" << url.host();
}

void SourceSubscriptionDialog::refreshAll()
{
    if (m_busy)
        return;
    if (m_http == nullptr) {
        QMessageBox::warning(this, tr("无法刷新"), tr("当前没有可用的网络服务。"));
        return;
    }
    if (m_urls.isEmpty()) {
        QMessageBox::information(this, tr("没有订阅"),
                                 tr("请先添加至少一个订阅地址。"));
        return;
    }

    m_sources.clear();
    m_warnings.clear();
    m_fetchIndex = 0;
    ++m_generation;
    setBusy(true);
    m_status->setText(tr("正在刷新 %1 个订阅…").arg(m_urls.size()));
    MVP_LOG_INFO(lcSourceSubscriptionDialog) << "开始刷新搜索源订阅"
                                            << m_urls.size();
    fetchNext();
}

void SourceSubscriptionDialog::fetchNext()
{
    if (m_fetchIndex >= m_urls.size()) {
        finishFetch();
        return;
    }

    const int generation = m_generation;
    const QUrl url(m_urls.at(m_fetchIndex));
    if (!url.isValid() || url.host().isEmpty()
        || (url.scheme() != QLatin1String("http")
            && url.scheme() != QLatin1String("https"))) {
        m_warnings.append(tr("跳过无效订阅地址：%1").arg(url.toString()));
        ++m_fetchIndex;
        fetchNext();
        return;
    }

    m_status->setText(tr("正在读取 %1（%2/%3）…")
                          .arg(url.host())
                          .arg(m_fetchIndex + 1)
                          .arg(m_urls.size()));

    QPointer<SourceSubscriptionDialog> self(this);
    m_http->fetch(url, QByteArray(), QHash<QString, QString>(),
                  [this, self, generation, url](QNetworkReply *reply) {
        if (self.isNull()) {
            if (reply != nullptr)
                reply->deleteLater();
            return;
        }
        if (generation != m_generation) {
            if (reply != nullptr)
                reply->deleteLater();
            return;
        }

        const QString host = url.host();
        if (reply == nullptr) {
            m_warnings.append(tr("%1：请求失败（地址被拒绝或重定向过多）").arg(host));
        } else if (!HttpClient::isHttpSuccess(reply)) {
            m_warnings.append(tr("%1：HTTP %2")
                                  .arg(host)
                                  .arg(reply->attribute(
                                           QNetworkRequest::HttpStatusCodeAttribute)
                                           .toInt()));
        } else {
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
            if (tooLarge) {
                m_warnings.append(tr("%1：配置包超过允许大小").arg(host));
            } else {
                SourcePackage package;
                QString error;
                if (!parseSourcePackage(raw, &package, &error)) {
                    m_warnings.append(tr("%1：%2").arg(host, error));
                } else {
                    for (const QString &warning : package.warnings)
                        m_warnings.append(tr("%1：%2").arg(host, warning));
                    QStringList sanitizeWarnings;
                    const QVector<SourceConfig> safe =
                        sanitizeRemoteSources(package.sources, &sanitizeWarnings);
                    for (const QString &warning : sanitizeWarnings)
                        m_warnings.append(tr("%1：%2").arg(host, warning));
                    m_sources.append(safe);
                    MVP_LOG_INFO(lcSourceSubscriptionDialog)
                        << "订阅读取成功" << host << safe.size();
                }
            }
        }

        if (reply != nullptr)
            reply->deleteLater();
        ++m_fetchIndex;
        fetchNext();
    },
                  NetLimits::kJsonBytes, url);
}

void SourceSubscriptionDialog::finishFetch()
{
    setBusy(false);
    m_btnApply->setEnabled(!m_sources.isEmpty());
    if (m_sources.isEmpty()) {
        m_status->setText(tr("没有取到可用源。%1")
                              .arg(m_warnings.isEmpty()
                                       ? QString()
                                       : QStringLiteral("\n") + m_warnings.join(QLatin1Char('\n'))));
    } else {
        QString text = tr("已取回 %1 个源，可应用到源列表。").arg(m_sources.size());
        if (!m_warnings.isEmpty())
            text += QStringLiteral("\n") + m_warnings.join(QLatin1Char('\n'));
        m_status->setText(text);
    }
    MVP_LOG_INFO(lcSourceSubscriptionDialog) << "订阅刷新结束，源"
                                            << m_sources.size() << "警告"
                                            << m_warnings.size();
}

void SourceSubscriptionDialog::setBusy(bool busy)
{
    m_busy = busy;
    m_urlEdit->setEnabled(!busy);
    m_btnAdd->setEnabled(!busy);
    m_btnRemove->setEnabled(!busy && m_list->currentRow() >= 0);
    m_btnRefresh->setEnabled(!busy);
    if (busy)
        m_btnApply->setEnabled(false);
}

void SourceSubscriptionDialog::markResultsStale()
{
    if (m_sources.isEmpty())
        return;
    m_sources.clear();
    m_warnings.clear();
    m_btnApply->setEnabled(false);
    m_status->setText(tr("订阅地址已变化，请重新刷新后再应用。"));
}

void SourceSubscriptionDialog::accept()
{
    if (m_sources.isEmpty()) {
        QMessageBox::information(this, tr("没有可应用的源"),
                                 tr("请先刷新订阅并成功取回至少一个源。"));
        return;
    }
    QDialog::accept();
}
