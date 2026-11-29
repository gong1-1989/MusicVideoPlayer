/// @file LyricsDownloader.cpp
/// @brief 下载完成后抓取歌词并生成同名 .lrc 旁车文本。
#include "lyrics/LyricsDownloader.h"
#include "util/Logging.h"

#include "lyrics/LrcParser.h"
#include "lyrics/LyricsText.h"
#include "net/HttpClient.h"
#include "net/NetLimits.h"

#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QSaveFile>

Q_LOGGING_CATEGORY(lcLyricsDownload, "mvp.lyrics.download")

namespace {

/// 歌词接口响应很小；同时限制在途数量，避免批量下载时对歌词站打出并发洪峰。
constexpr int kMaxConcurrentLyricDownloads = 2;

QString displayName(const MediaItem &item)
{
    const QString title = item.title.trimmed();
    return title.isEmpty() ? QObject::tr("未命名条目") : title;
}

} // namespace

LyricsDownloader::LyricsDownloader(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

LyricsDownloader::~LyricsDownloader()
{
    clear();
}

/// @brief 排队一首歌的歌词请求。
/// @param item 已完成下载的媒体条目。
/// @param audioPath 音频最终路径；歌词按它的 basename 生成旁车文件。
void LyricsDownloader::enqueue(const MediaItem &item, const QString &audioPath)
{
    if (item.type != MediaType::Music || audioPath.trimmed().isEmpty())
        return;

    const QUrl url = item.lyricUrl;
    if (!url.isValid() || url.isEmpty()) {
        MVP_LOG_DEBUG(lcLyricsDownload) << "条目没有歌词地址，跳过：" << displayName(item);
        return;
    }
    if (!url.isLocalFile() && url.scheme() != QLatin1String("http")
        && url.scheme() != QLatin1String("https")) {
        MVP_LOG_DEBUG(lcLyricsDownload) << "歌词地址协议不支持，跳过："
                                        << HttpClient::redactUrl(url);
        return;
    }

    m_queue.append(Pending{item, audioPath});
    pump();
}

void LyricsDownloader::clear()
{
    m_queue.clear();
    const auto replies = m_active.keys();
    m_active.clear();
    for (QNetworkReply *reply : replies) {
        if (reply == nullptr)
            continue;
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
}

QString LyricsDownloader::sidecarPathFor(const QString &audioPath)
{
    const QFileInfo info(audioPath);
    if (audioPath.trimmed().isEmpty() || info.absolutePath().isEmpty())
        return QString();
    return info.absolutePath() + QLatin1Char('/') + info.completeBaseName()
           + QStringLiteral(".lrc");
}

bool LyricsDownloader::writeLyricsFile(const QString &targetPath, const QString &text,
                                       QString *error)
{
    if (targetPath.trimmed().isEmpty() || text.trimmed().isEmpty()) {
        if (error != nullptr)
            *error = tr("歌词路径或内容为空");
        return false;
    }

    QSaveFile file(targetPath);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error != nullptr)
            *error = file.errorString();
        return false;
    }
    QByteArray data = text.toUtf8();
    if (!data.endsWith('\n'))
        data.append('\n');
    if (file.write(data) != data.size()) {
        if (error != nullptr)
            *error = file.errorString();
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        if (error != nullptr)
            *error = file.errorString();
        return false;
    }
    return true;
}

bool LyricsDownloader::hasPlayableLyrics(const QByteArray &payload)
{
    return !LyricsText::parsePayload(payload).isEmpty();
}

/// @brief 在并发上限内启动排队请求。
void LyricsDownloader::pump()
{
    if (m_pumping)
        return;
    m_pumping = true;
    while (m_active.size() < kMaxConcurrentLyricDownloads && !m_queue.isEmpty()) {
        const Pending pending = m_queue.takeFirst();
        if (pending.item.lyricUrl.isLocalFile()) {
            startLocal(pending);
            continue;
        }
        if (m_http == nullptr) {
            emit lyricsFailed(pending.item, tr("网络模块未就绪，无法下载歌词"));
            continue;
        }

        // 与播放页歌词一致：把条目可信源站传给 HttpClient，阻止公网源把
        // 请求引到本机/内网地址。
        QNetworkReply *reply = m_http->get(pending.item.lyricUrl, QByteArray(),
                                          QHash<QString, QString>(),
                                          NetLimits::kJsonBytes,
                                          pending.item.sourceOrigin);
        if (reply == nullptr) {
            emit lyricsFailed(pending.item, tr("歌词请求未能发出"));
            continue;
        }
        m_active.insert(reply, pending);
        connect(reply, &QNetworkReply::finished, this, [this, reply] {
            finishReply(reply);
        });
    }
    m_pumping = false;
}

void LyricsDownloader::startLocal(const Pending &pending)
{
    QFile file(pending.item.lyricUrl.toLocalFile());
    if (!file.open(QIODevice::ReadOnly)) {
        emit lyricsFailed(pending.item,
                          tr("无法读取本地歌词文件：%1").arg(file.errorString()));
        return;
    }
    deliver(pending, file.readAll());
}

/// @brief 网络歌词请求完成：校验状态、大小和有效行后交给界面层。
void LyricsDownloader::finishReply(QNetworkReply *reply)
{
    const auto it = m_active.find(reply);
    if (it == m_active.end()) {
        reply->deleteLater();
        return;
    }
    const Pending pending = it.value();
    m_active.erase(it);
    reply->deleteLater();

    if (!HttpClient::isHttpSuccess(reply)) {
        const QString message = HttpClient::describeError(reply);
        MVP_LOG_WARNING(lcLyricsDownload) << "歌词下载失败：" << displayName(pending.item)
                                    << message;
        emit lyricsFailed(pending.item, message);
        pump();
        return;
    }

    bool tooLarge = false;
    const QByteArray payload =
        HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    if (tooLarge) {
        const QString message = tr("歌词响应超过 2 MB 上限");
        MVP_LOG_WARNING(lcLyricsDownload) << message << displayName(pending.item);
        emit lyricsFailed(pending.item, message);
    } else if (payload.isEmpty()) {
        MVP_LOG_DEBUG(lcLyricsDownload) << "歌词响应为空，跳过：" << displayName(pending.item);
    } else {
        deliver(pending, payload);
    }
    pump();
}

void LyricsDownloader::deliver(const Pending &pending, const QByteArray &payload)
{
    const QVector<LrcLine> lines = LyricsText::parsePayload(payload);
    if (lines.isEmpty()) {
        // 接口返回“无歌词”或只有元信息时不生成空文件，也不当作失败。
        MVP_LOG_DEBUG(lcLyricsDownload) << "没有可用歌词行，跳过：" << displayName(pending.item);
        return;
    }

    const QString targetPath = sidecarPathFor(pending.audioPath);
    if (targetPath.isEmpty()) {
        emit lyricsFailed(pending.item, tr("无法生成歌词文件路径"));
        return;
    }
    emit lyricsFetched(pending.item, targetPath, LyricsText::fromPayload(payload));
}
