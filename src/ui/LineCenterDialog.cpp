/// @file LineCenterDialog.cpp
/// @brief 线路中心：候选线路展示、首字节测速、手动锁定与一次性选线播放。
#include "ui/LineCenterDialog.h"

#include "net/HttpClient.h"
#include "net/MediaPageResolver.h"
#include "ui/ThemeManager.h"
#include "util/HeaderPolicy.h"
#include "util/Logging.h"
#include "util/MediaExtensions.h"

#include <QCloseEvent>
#include <QColor>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFont>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QSharedPointer>
#include <QShowEvent>
#include <QStringList>
#include <QTableWidget>
#include <QVBoxLayout>

#include <utility>

Q_LOGGING_CATEGORY(lcLineCenterDialog, "mvp.linecenter.dialog")

namespace {

constexpr int kColumnLine = 0;
constexpr int kColumnType = 1;
constexpr int kColumnLatency = 2;
constexpr int kColumnResult = 3;
constexpr int kColumnAddress = 4;
constexpr int kColumnLock = 5;

constexpr int kProbeConcurrency = 3;
constexpr int kProbeTimeoutMs = 5000;
constexpr qint64 kMaxProbeBytes = 64 * 1024;

struct ProbeState
{
    QElapsedTimer clock;
    qint64 firstByteMs = -1;
    bool tooLarge = false;
};

QTableWidgetItem *readOnlyItem(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    return item;
}

bool isOnlineUrl(const QUrl &url)
{
    return url.isValid()
        && (url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0
            || url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0);
}

} // namespace

LineCenterDialog::LineCenterDialog(const MediaItem &item, QWidget *parent)
    : QDialog(parent), m_item(item)
{
    setObjectName(QStringLiteral("LineCenterDialog"));
    setWindowTitle(tr("线路中心"));
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    // 独立窗口的原生标题栏需显式套用主题，否则系统白底会与
    // 深色线路表格形成割裂。
    ThemeManager::instance().applyWindowChrome(this);
    resize(940, 520);

    m_network = new QNetworkAccessManager(this);
    m_network->setTransferTimeout(kProbeTimeoutMs);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(10);

    auto *title = new QLabel(tr("线路中心"), this);
    QFont titleFont = title->font();
    titleFont.setBold(true);
    titleFont.setPointSize(titleFont.pointSize() + 2);
    title->setFont(titleFont);
    layout->addWidget(title);

    m_summary = new QLabel(this);
    m_summary->setWordWrap(true);
    layout->addWidget(m_summary);

    m_table = new QTableWidget(this);
    m_table->setColumnCount(6);
    m_table->setHorizontalHeaderLabels(
        {tr("线路"), tr("类型"), tr("延迟"), tr("最近结果"), tr("地址"), tr("锁定")});
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(true);
    m_table->setShowGrid(false);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(kColumnLine, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(kColumnAddress, QHeaderView::Stretch);
    m_table->setColumnWidth(kColumnType, 80);
    m_table->setColumnWidth(kColumnLatency, 90);
    m_table->setColumnWidth(kColumnResult, 170);
    m_table->setColumnWidth(kColumnLock, 70);
    layout->addWidget(m_table, 1);

    // 测速只取首字节；提示必须让用户知道不会顺带把整部影片下载下来。
    m_hint = new QLabel(this);
    m_hint->setWordWrap(true);
    layout->addWidget(m_hint);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_probe = new QPushButton(tr("重新测速"), this);
    m_lock = new QPushButton(tr("锁定选中"), this);
    m_unlock = new QPushButton(tr("清除锁定"), this);
    m_play = new QPushButton(tr("用此线路播放"), this);
    auto *close = new QPushButton(tr("关闭"), this);
    buttons->addWidget(m_probe);
    buttons->addWidget(m_lock);
    buttons->addWidget(m_unlock);
    buttons->addWidget(m_play);
    buttons->addStretch(1);
    buttons->addWidget(close);
    layout->addLayout(buttons);

    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    connect(m_probe, &QPushButton::clicked, this, &LineCenterDialog::probeAll);
    connect(m_lock, &QPushButton::clicked, this, &LineCenterDialog::lockSelected);
    connect(m_unlock, &QPushButton::clicked, this, &LineCenterDialog::unlockSelected);
    connect(m_play, &QPushButton::clicked, this, &LineCenterDialog::playSelected);
    connect(close, &QPushButton::clicked, this, &LineCenterDialog::close);
    connect(m_table, &QTableWidget::itemSelectionChanged, this,
            &LineCenterDialog::updateButtons);

    setStatus(tr("选择一条线路后可以锁定或直接播放；“重新测速”会并发检查全部在线线路。"));
    refresh();
    MVP_LOG_INFO(lcLineCenterDialog) << "打开线路中心" << m_item.displayName()
                                     << "候选" << m_rows.size() << "锁定"
                                     << m_lockedKey;
}

void LineCenterDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    refresh();
}

void LineCenterDialog::closeEvent(QCloseEvent *event)
{
    cancelProbes();
    QDialog::closeEvent(event);
}

/// @brief 重建候选行，保留当前选中的线路身份。
void LineCenterDialog::refresh()
{
    const int selected = selectedRow();
    const QString selectedKey =
        (selected >= 0 && selected < m_rows.size()) ? m_rows.at(selected).key : QString();
    if (cancelProbes())
        setStatus(tr("已取消正在进行的测速。"));

    m_lockedKey = LineCenterStore::lockedLineKeyForItem(m_item);
    QVector<QUrl> candidates = LineCenterStore::candidateLines(m_item);
    if (candidates.isEmpty() && m_item.url.isValid())
        candidates.append(m_item.url);

    m_rows.clear();
    m_rows.reserve(candidates.size());
    for (const QUrl &url : std::as_const(candidates)) {
        LineRow row;
        row.url = url;
        row.key = LineCenterStore::lineKey(url);
        row.typeText = typeTextFor(url);
        row.title = lineTitle(url);
        row.addressText = url.isLocalFile()
            ? QDir::toNativeSeparators(url.toLocalFile())
            : HttpClient::redactUrl(url);
        row.state = LineCenterStore::stateFor(url);
        m_rows.append(row);
    }

    m_table->setRowCount(m_rows.size());
    for (int i = 0; i < m_rows.size(); ++i)
        updateRow(i);

    if (!selectedKey.isEmpty()) {
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).key == selectedKey) {
                m_table->selectRow(i);
                break;
            }
        }
    }
    if (m_table->currentRow() < 0 && m_table->rowCount() > 0)
        m_table->selectRow(0);

    if (MediaPageResolver::needsResolution(m_item)) {
        m_hint->setText(tr("测速只请求 1 字节（Range: bytes=0-0），5 秒超时，不会下载完整媒体。\n"
                           "该条目是网页播放页：候选里可能只有页面地址，真实直链要等播放器解析后才出现；"
                           "锁定页面地址不会加速解析。"));
    } else {
        m_hint->setText(tr("测速只请求 1 字节（Range: bytes=0-0），5 秒超时，不会下载完整媒体。\n"
                           "手动锁定后，启动失败不会自动换线；已有完整本地缓存时仍优先播放缓存。"));
    }

    updateSummary();
    updateButtons();
}

/// @brief 只更新一行，测速完成时避免整表重建打断用户选择。
void LineCenterDialog::updateRow(int row)
{
    if (row < 0 || row >= m_rows.size())
        return;
    LineRow &line = m_rows[row];
    line.state = LineCenterStore::stateFor(line.url);
    const bool locked = !line.key.isEmpty() && line.key == m_lockedKey;

    auto *title = readOnlyItem(line.title);
    title->setToolTip(tr("完整地址（已脱敏）：%1").arg(line.addressText));
    m_table->setItem(row, kColumnLine, title);

    m_table->setItem(row, kColumnType, readOnlyItem(line.typeText));

    auto *latency = readOnlyItem(formatLatency(line.state.latencyMs));
    latency->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_table->setItem(row, kColumnLatency, latency);

    auto *result = readOnlyItem(formatResult(line.state, locked));
    result->setToolTip(tr("最近成功：%1\n最近失败：%2\n失败原因：%3")
                           .arg(formatStamp(line.state.lastSuccessAtMs),
                                formatStamp(line.state.lastFailureAtMs),
                                line.state.lastError.isEmpty() ? tr("无") : line.state.lastError));
    if (line.state.lastFailureAtMs > line.state.lastSuccessAtMs)
        result->setForeground(ThemeManager::instance().readableOnSurface(
            QColor(QStringLiteral("#e06c75"))));
    else if (line.state.lastSuccessAtMs > 0)
        result->setForeground(ThemeManager::instance().readableOnSurface(
            QColor(QStringLiteral("#98c379"))));
    m_table->setItem(row, kColumnResult, result);

    auto *address = readOnlyItem(line.addressText);
    address->setToolTip(line.addressText);
    m_table->setItem(row, kColumnAddress, address);

    auto *lock = readOnlyItem(locked ? tr("已锁定") : QString());
    lock->setTextAlignment(Qt::AlignCenter);
    if (locked)
        lock->setForeground(ThemeManager::instance().readableOnSurface(
            QColor(QStringLiteral("#61afef"))));
    m_table->setItem(row, kColumnLock, lock);
}

void LineCenterDialog::updateSummary()
{
    const QString typeText = m_item.type == MediaType::Video ? tr("影视") : tr("音乐");
    QString text = tr("%1 · %2 · %3 条候选线路")
                       .arg(m_item.displayName(), typeText)
                       .arg(m_rows.size());
    if (!m_lockedKey.isEmpty()) {
        for (const LineRow &row : std::as_const(m_rows)) {
            if (row.key == m_lockedKey) {
                text += tr(" · 已锁定：%1").arg(row.title);
                break;
            }
        }
    }
    m_summary->setText(text);
}

void LineCenterDialog::updateButtons()
{
    const int row = selectedRow();
    const bool hasSelection = row >= 0;
    const bool online = hasSelection && isOnlineUrl(m_rows.at(row).url);
    m_probe->setEnabled(m_rows.size() > 0);
    m_lock->setEnabled(online);
    m_unlock->setEnabled(!m_lockedKey.isEmpty());
    m_play->setEnabled(hasSelection);
}

int LineCenterDialog::selectedRow() const
{
    if (m_table == nullptr)
        return -1;
    const int row = m_table->currentRow();
    return (row >= 0 && row < m_rows.size()) ? row : -1;
}

void LineCenterDialog::setStatus(const QString &text, bool warning)
{
    if (m_status == nullptr)
        return;
    m_status->setText(text);
    m_status->setStyleSheet(
        warning ? QStringLiteral("color:%1;").arg(
                      ThemeManager::instance()
                          .readableOnSurface(QColor(QStringLiteral("#e06c75")))
                          .name())
                : QString());
}

/// @brief 取消全部在途测速；返回 true 表示确实取消过任务。
bool LineCenterDialog::cancelProbes()
{
    const bool hadWork = m_runningProbes > 0 || !m_probeQueue.isEmpty();
    ++m_generation;
    for (const QPointer<QNetworkReply> &reply : std::as_const(m_replies)) {
        if (reply)
            reply->abort();
    }
    m_replies.clear();
    m_probeQueue.clear();
    m_runningProbes = 0;
    m_probeTotal = 0;
    m_probeDone = 0;
    m_probeSuccess = 0;
    return hadWork;
}

/// @brief 全部在线线路入队；本地文件没有线路延迟概念，直接跳过。
void LineCenterDialog::probeAll()
{
    if (cancelProbes())
        setStatus(tr("已取消上一轮测速，开始新一轮。"));
    m_probeTotal = 0;
    m_probeDone = 0;
    m_probeSuccess = 0;
    for (int i = 0; i < m_rows.size(); ++i) {
        if (isOnlineUrl(m_rows.at(i).url))
            m_probeQueue.append(i);
    }
    m_probeTotal = m_probeQueue.size();
    if (m_probeTotal == 0) {
        setStatus(tr("没有可测速的在线线路；本地文件不需要测速。"), true);
        updateButtons();
        return;
    }

    setStatus(tr("正在测速（0/%1）。").arg(m_probeTotal));
    startNextProbe();
    updateButtons();
}

void LineCenterDialog::startNextProbe()
{
    while (m_runningProbes < kProbeConcurrency && !m_probeQueue.isEmpty()) {
        const int row = m_probeQueue.takeFirst();
        if (row < 0 || row >= m_rows.size())
            continue;
        launchProbe(row);
    }
    if (m_probeDone >= m_probeTotal && m_runningProbes == 0 && m_probeTotal > 0) {
        setStatus(tr("测速完成：%1 条线路，%2 条成功。")
                      .arg(m_probeTotal)
                      .arg(m_probeSuccess));
    } else if (m_probeTotal > 0) {
        setStatus(tr("正在测速（已完成 %1/%2）。").arg(m_probeDone).arg(m_probeTotal));
    }
}

void LineCenterDialog::launchProbe(int row)
{
    const QUrl target = m_rows.at(row).url;
    QNetworkRequest request(target);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(kProbeTimeoutMs);
    request.setHeader(QNetworkRequest::UserAgentHeader, HttpClient::userAgent());
    request.setRawHeader("Range", "bytes=0-0");
    request.setRawHeader("Accept", "*/*");
    // 源站要求 Referer/Cookie 时才可能返回 200/206；跨 host 的凭据仍按统一策略裁剪。
    const QHash<QString, QString> safeHeaders =
        HeaderPolicy::sanitizedForTarget(target, m_item.headers, m_item.sourceOrigin);
    for (auto it = safeHeaders.cbegin(); it != safeHeaders.cend(); ++it)
        request.setRawHeader(it.key().toUtf8(), it.value().toUtf8());

    auto *reply = m_network->get(request);
    m_replies.append(reply);
    ++m_runningProbes;

    auto state = QSharedPointer<ProbeState>::create();
    state->clock.start();
    connect(reply, &QNetworkReply::metaDataChanged, this, [state] {
        if (state->firstByteMs < 0)
            state->firstByteMs = state->clock.elapsed();
    });
    connect(reply, &QNetworkReply::downloadProgress, this,
            [state, reply](qint64 received, qint64 total) {
                Q_UNUSED(total)
                if (!state->tooLarge && received > kMaxProbeBytes) {
                    // 服务端忽略了 Range：已经拿到首字节，本轮仍算线路可用；
                    // 继续读完会把整部影片拖下来，必须立刻中止。
                    state->tooLarge = true;
                    reply->abort();
                }
            });

    const int generation = m_generation;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, row, generation, state] {
                if (generation != m_generation) {
                    reply->deleteLater();
                    return;
                }

                if (m_runningProbes > 0)
                    --m_runningProbes;
                const int statusCode =
                    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const bool success = state->firstByteMs >= 0 && statusCode >= 200
                                     && statusCode < 400;
                QString error;
                if (!success) {
                    error = statusCode > 0 ? tr("HTTP %1").arg(statusCode)
                                           : reply->errorString();
                }
                if (row >= 0 && row < m_rows.size()) {
                    LineCenterStore::recordProbe(m_rows.at(row).url, success,
                                                 success ? state->firstByteMs : -1, error);
                    updateRow(row);
                }
                if (success)
                    ++m_probeSuccess;
                ++m_probeDone;
                reply->deleteLater();

                if (success) {
                    setStatus(tr("线路可用：%1，首字节 %2。")
                                  .arg(row >= 0 && row < m_rows.size() ? m_rows.at(row).title
                                                                       : QString(),
                                       formatLatency(state->firstByteMs)));
                } else if (row >= 0 && row < m_rows.size()) {
                    setStatus(tr("线路失败：%1，%2。")
                                  .arg(m_rows.at(row).title,
                                       error.isEmpty() ? tr("无响应") : error),
                              true);
                }
                startNextProbe();
            });
}

void LineCenterDialog::lockSelected()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const LineRow &line = m_rows.at(row);
    if (!isOnlineUrl(line.url)) {
        setStatus(tr("本地文件没有线路可锁定。"), true);
        return;
    }
    if (!LineCenterStore::setLockedLineKeyForItem(m_item, line.key)) {
        setStatus(tr("锁定失败：线路记录无法写入数据目录。"), true);
        return;
    }
    m_lockedKey = line.key;
    for (int i = 0; i < m_rows.size(); ++i)
        updateRow(i);
    updateSummary();
    updateButtons();
    setStatus(tr("已锁定“%1”。之后启动失败不会自动换线；已有完整本地缓存时仍优先缓存。")
                  .arg(line.title));
}

void LineCenterDialog::unlockSelected()
{
    if (m_lockedKey.isEmpty()) {
        setStatus(tr("当前没有锁定线路。"));
        return;
    }
    if (!LineCenterStore::setLockedLineKeyForItem(m_item, QString())) {
        setStatus(tr("清除锁定失败：线路记录无法写入数据目录。"), true);
        return;
    }
    m_lockedKey.clear();
    for (int i = 0; i < m_rows.size(); ++i)
        updateRow(i);
    updateSummary();
    updateButtons();
    setStatus(tr("已清除手动锁定，启动失败会按候选顺序自动回退。"));
}

void LineCenterDialog::playSelected()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const QUrl line = m_rows.at(row).url;
    if (!line.isValid()) {
        setStatus(tr("这条线路地址无效。"), true);
        return;
    }
    emit playLineRequested(m_item, line);
    accept();
}

QString LineCenterDialog::typeTextFor(const QUrl &url)
{
    if (url.isLocalFile())
        return tr("本地");
    const QString suffix = MediaExtensions::suffixFromUrl(url).toLower();
    if (suffix == QLatin1String("m3u8"))
        return QStringLiteral("HLS");
    if (MediaExtensions::isAudioSuffix(suffix))
        return tr("音频");
    if (MediaExtensions::isDownloadVideoSuffix(suffix))
        return tr("视频");
    return tr("页面/未知");
}

QString LineCenterDialog::lineTitle(const QUrl &url)
{
    if (url.isLocalFile())
        return QFileInfo(url.toLocalFile()).fileName();
    QString title = url.host();
    if (url.port() > 0)
        title += QLatin1Char(':') + QString::number(url.port());
    title += url.path();
    if (title.isEmpty())
        title = url.toDisplayString(QUrl::RemoveQuery | QUrl::RemoveFragment
                                    | QUrl::RemoveUserInfo);
    return title;
}

QString LineCenterDialog::formatLatency(qint64 latencyMs)
{
    return latencyMs >= 0 ? tr("%1 ms").arg(latencyMs) : tr("—");
}

QString LineCenterDialog::formatResult(const LineCenterStore::LineState &state, bool locked)
{
    QStringList parts;
    if (locked)
        parts.append(tr("已锁定"));
    if (state.lastSuccessAtMs == 0 && state.lastFailureAtMs == 0) {
        parts.append(tr("未测速"));
    } else if (state.lastSuccessAtMs >= state.lastFailureAtMs) {
        parts.append(tr("成功 %1").arg(formatLatency(state.latencyMs)));
        parts.append(formatStamp(state.lastSuccessAtMs));
    } else {
        parts.append(tr("失败"));
        parts.append(formatStamp(state.lastFailureAtMs));
    }
    return parts.join(QStringLiteral(" · "));
}

QString LineCenterDialog::formatStamp(qint64 ms)
{
    if (ms <= 0)
        return tr("无");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("MM-dd HH:mm"));
}
