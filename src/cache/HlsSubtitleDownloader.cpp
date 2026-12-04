/// @file HlsSubtitleDownloader.cpp
/// @brief HLS 独立字幕轨下载与 WebVTT 合并实现。
#include "cache/HlsSubtitleDownloader.h"

#include "net/HttpClient.h"
#include "stream/HlsPlaylist.h"
#include "util/HeaderPolicy.h"
#include "util/Logging.h"

#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>

#include <algorithm>

Q_LOGGING_CATEGORY(lcHlsSubtitle, "mvp.cache.subtitle")

namespace {

/// 单个字幕分片的接收上限。正常字幕只有几十 KB，32MB 足够挡住异常大文件。
constexpr qint64 kSubtitleBytes = 32 * 1024 * 1024;

/// 解析 WebVTT 时间戳为毫秒；支持 `HH:MM:SS.mmm` 和 `MM:SS.mmm`。
bool parseTimestampMs(const QString &text, qint64 *value)
{
    if (value == nullptr)
        return false;
    QStringList parts = text.trimmed().split(QLatin1Char(':'));
    if (parts.size() < 2 || parts.size() > 3)
        return false;
    qint64 hours = 0;
    qint64 minutes = 0;
    if (parts.size() == 3) {
        bool ok = false;
        hours = parts.at(0).toLongLong(&ok);
        if (!ok)
            return false;
        minutes = parts.at(1).toLongLong(&ok);
        if (!ok)
            return false;
    } else {
        minutes = parts.at(0).toLongLong();
    }
    const QString secondsPart = parts.last();
    const int dot = secondsPart.indexOf(QLatin1Char('.'));
    if (dot <= 0)
        return false;
    bool ok = false;
    const qint64 seconds = secondsPart.left(dot).toLongLong(&ok);
    if (!ok)
        return false;
    const QString fraction = secondsPart.mid(dot + 1);
    if (fraction.size() != 3)
        return false;
    const qint64 millis = fraction.toLongLong(&ok);
    if (!ok)
        return false;
    *value = ((hours * 60 + minutes) * 60 + seconds) * 1000 + millis;
    return true;
}

QString formatTimestampMs(qint64 ms)
{
    if (ms < 0)
        ms = 0;
    const qint64 hours = ms / 3600000;
    ms %= 3600000;
    const qint64 minutes = ms / 60000;
    ms %= 60000;
    const qint64 seconds = ms / 1000;
    ms %= 1000;
    return QStringLiteral("%1:%2:%3.%4")
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(seconds, 2, 10, QLatin1Char('0'))
        .arg(ms, 3, 10, QLatin1Char('0'));
}

/// 从分片头部的 X-TIMESTAMP-MAP 计算媒体时间轴偏移（毫秒）。
/// MPEGTS 以 90kHz 计时，LOCAL 是分片内 cue 的本地起点。
qint64 timestampMapOffsetMs(const QString &segment)
{
    const QRegularExpression re(
        QStringLiteral("X-TIMESTAMP-MAP\\s*=\\s*MPEGTS:(\\d+)\\s*,\\s*LOCAL:"
                       "((?:\\d{2}:)?\\d{2}:\\d{2}\\.\\d{3})"));
    const QRegularExpressionMatch match = re.match(segment);
    if (!match.hasMatch())
        return 0;
    bool ok = false;
    const qint64 mpegts = match.captured(1).toLongLong(&ok);
    if (!ok)
        return 0;
    qint64 localMs = 0;
    if (!parseTimestampMs(match.captured(2), &localMs))
        return 0;
    return mpegts / 90 - localMs;
}

/// 找到 cue timing 行并返回起始时间；不是 cue 块返回 -1。
qint64 cueStartMs(const QString &block)
{
    static const QRegularExpression timing(
        QStringLiteral("((?:\\d{2}:)?\\d{2}:\\d{2}\\.\\d{3})\\s*-->\\s*"
                       "((?:\\d{2}:)?\\d{2}:\\d{2}\\.\\d{3})"));
    const QRegularExpressionMatch match = timing.match(block);
    if (!match.hasMatch())
        return -1;
    qint64 start = 0;
    return parseTimestampMs(match.captured(1), &start) ? start : -1;
}

QString shiftCueBlock(const QString &block, qint64 offsetMs)
{
    static const QRegularExpression timing(
        QStringLiteral("((?:\\d{2}:)?\\d{2}:\\d{2}\\.\\d{3})\\s*-->\\s*"
                       "((?:\\d{2}:)?\\d{2}:\\d{2}\\.\\d{3})(.*)"));
    const QRegularExpressionMatch match = timing.match(block);
    if (!match.hasMatch())
        return QString();
    qint64 start = 0;
    qint64 end = 0;
    if (!parseTimestampMs(match.captured(1), &start)
        || !parseTimestampMs(match.captured(2), &end)) {
        return QString();
    }
    const QString settings = match.captured(3);
    QString shifted = block;
    shifted.replace(match.capturedStart(0), match.capturedLength(0),
                    formatTimestampMs(start + offsetMs) + QStringLiteral(" --> ")
                        + formatTimestampMs(end + offsetMs) + settings);
    return shifted;
}

QString simplifyNewlines(QString text)
{
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    if (text.startsWith(QChar(0xFEFF)))
        text.remove(0, 1);
    return text;
}

} // namespace

HlsSubtitleDownloader::HlsSubtitleDownloader(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

void HlsSubtitleDownloader::start(const QUrl &subtitleUrl,
                                  const QHash<QString, QString> &headers,
                                  const QUrl &sourceOrigin,
                                  const QString &outputPath)
{
    if (m_http == nullptr || !subtitleUrl.isValid() || outputPath.isEmpty()) {
        emit finished(false, outputPath, tr("字幕地址或输出路径无效"));
        return;
    }
    m_headers = headers;
    m_sourceOrigin = sourceOrigin;
    m_outputPath = outputPath;
    m_playlistUrl = subtitleUrl;
    m_segments.clear();
    m_segmentRanges.clear();
    m_segmentBodies.clear();
    m_nextSegment = 0;
    m_active = true;
    const qint64 generation = ++m_generation;
    QPointer<HlsSubtitleDownloader> self(this);
    fetchBody(subtitleUrl, QByteArray(),
              [self, generation](const QByteArray &body, const QUrl &finalUrl,
                                 const QString &error) {
                  if (self.isNull() || generation != self->m_generation)
                      return;
                  self->handleFirstResponse(body, finalUrl, error);
              });
}

void HlsSubtitleDownloader::cancel()
{
    if (!m_active)
        return;
    m_active = false;
    ++m_generation;
    if (!m_reply.isNull()) {
        m_reply->abort();
        m_reply->deleteLater();
        m_reply = nullptr;
    }
}

void HlsSubtitleDownloader::fetchBody(const QUrl &url, const QByteArray &range,
                                      const BodyCallback &callback)
{
    if (!m_active || m_http == nullptr || !url.isValid())
        return;
    const qint64 generation = m_generation;
    const QHash<QString, QString> headers =
        HeaderPolicy::sanitizedForTarget(url, m_headers, m_sourceOrigin);
    QPointer<HlsSubtitleDownloader> self(this);
    m_http->fetch(
        url, range, headers,
        [self, generation, url, callback](QNetworkReply *reply) {
            if (self.isNull() || generation != self->m_generation) {
                if (reply != nullptr) {
                    reply->abort();
                    reply->deleteLater();
                }
                return;
            }
            if (reply == nullptr) {
                callback(QByteArray(), url, QObject::tr("字幕请求失败（重定向或协议不允许）"));
                return;
            }
            self->m_reply = reply;
            QObject::connect(reply, &QNetworkReply::finished, self,
                             [self, generation, reply, callback] {
                                 if (self.isNull() || generation != self->m_generation) {
                                     reply->deleteLater();
                                     return;
                                 }
                                 if (!self->m_reply.isNull()
                                     && self->m_reply == reply) {
                                     self->m_reply = nullptr;
                                 }
                                 const QUrl finalUrl = reply->url();
                                 if (!HttpClient::isHttpSuccess(reply)) {
                                     const QString error = HttpClient::describeError(reply);
                                     reply->deleteLater();
                                     callback(QByteArray(), finalUrl, error);
                                     return;
                                 }
                                 bool exceeded = false;
                                 const QByteArray body = HttpClient::readAllLimited(
                                     reply, kSubtitleBytes, &exceeded);
                                 reply->deleteLater();
                                 if (exceeded) {
                                     callback(QByteArray(), finalUrl,
                                              QObject::tr("字幕响应超过大小上限"));
                                     return;
                                 }
                                 callback(body, finalUrl, QString());
                             });
        },
        kSubtitleBytes, m_sourceOrigin);
}

void HlsSubtitleDownloader::handleFirstResponse(const QByteArray &body,
                                                const QUrl &finalUrl,
                                                const QString &error)
{
    if (!m_active)
        return;
    if (!error.isEmpty()) {
        fail(error);
        return;
    }
    const QString text = simplifyNewlines(QString::fromUtf8(body));
    if (!text.trimmed().startsWith(QLatin1String("#EXTM3U"))) {
        // 直链 .vtt/.srt：保持原样，交给 FFmpeg 按内容识别。
        finishWithBody(body);
        return;
    }
    if (text.contains(QLatin1String("#EXT-X-KEY"))) {
        fail(tr("字幕列表已加密，暂不支持下载"));
        return;
    }

    HlsPlaylist::MediaParseOptions options;
    options.requireExtinf = false;
    options.strict = false;
    QString parseError;
    const auto info = HlsPlaylist::parseMedia(body, finalUrl, options, &parseError);
    if (info.isNull() || info->segments.isEmpty()) {
        fail(parseError.isEmpty() ? tr("字幕播放列表里没有可用分片") : parseError);
        return;
    }
    m_playlistUrl = finalUrl;
    m_segmentBodies.clear();
    for (const auto &segment : info->segments) {
        if (segment.initSegment)
            continue;
        m_segments.append(segment.url);
        m_segmentRanges.append(segment.range);
    }
    if (m_segments.isEmpty()) {
        fail(tr("字幕播放列表里没有可用分片"));
        return;
    }
    m_nextSegment = 0;
    fetchNextSegment();
}

void HlsSubtitleDownloader::fetchNextSegment()
{
    if (!m_active)
        return;
    if (m_nextSegment >= m_segments.size()) {
        const QString merged = mergeVttSegments(m_segmentBodies);
        if (merged.isEmpty()) {
            fail(tr("字幕分片合并失败或没有有效字幕"));
            return;
        }
        writeMerged(merged);
        return;
    }
    const int index = m_nextSegment;
    const qint64 generation = m_generation;
    QPointer<HlsSubtitleDownloader> self(this);
    fetchBody(m_segments.at(index), m_segmentRanges.at(index),
              [self, generation, index](const QByteArray &body, const QUrl &,
                                        const QString &error) {
                  if (self.isNull() || generation != self->m_generation)
                      return;
                  if (!error.isEmpty()) {
                      self->fail(QObject::tr("字幕分片 %1 下载失败：%2")
                                     .arg(index + 1)
                                     .arg(error));
                      return;
                  }
                  self->m_segmentBodies.append(body);
                  ++self->m_nextSegment;
                  self->fetchNextSegment();
              });
}

void HlsSubtitleDownloader::finishWithBody(const QByteArray &body)
{
    if (!m_active)
        return;
    const QByteArray normalized = body.startsWith("\xEF\xBB\xBF")
                                      ? body.mid(3)
                                      : body;
    QString error;
    if (!storeBody(normalized, &error)) {
        fail(error);
        return;
    }
    m_active = false;
    emit finished(true, m_outputPath, QString());
}

void HlsSubtitleDownloader::writeMerged(const QString &text)
{
    if (!m_active)
        return;
    QString error;
    if (!storeBody(text.toUtf8(), &error)) {
        fail(error);
        return;
    }
    m_active = false;
    emit finished(true, m_outputPath, QString());
}

/// @brief 原子写入字幕正文，避免磁盘满时留下截断字幕却报告成功。
/// @note 旧实现用 QFile 直接写且只判断 write() < 0；短写/close 失败都会被
///       当成成功。QSaveFile 的 commit() 可以一次性覆盖短写与落盘失败。
bool HlsSubtitleDownloader::storeBody(const QByteArray &body, QString *error)
{
    if (error != nullptr)
        error->clear();
    const QString dir = QFileInfo(m_outputPath).absolutePath();
    if (!dir.isEmpty() && !QDir().mkpath(dir)) {
        if (error != nullptr)
            *error = tr("无法创建字幕目录：%1").arg(dir);
        return false;
    }

    QSaveFile file(m_outputPath);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error != nullptr)
            *error = tr("无法写入字幕文件：%1").arg(file.errorString());
        return false;
    }
    const qint64 written = file.write(body);
    if (written != body.size()) {
        file.cancelWriting();
        if (error != nullptr)
            *error = tr("字幕文件写入不完整：%1/%2 字节")
                         .arg(written)
                         .arg(body.size());
        return false;
    }
    if (!file.commit()) {
        if (error != nullptr)
            *error = tr("字幕文件提交失败：%1").arg(file.errorString());
        return false;
    }
    return true;
}

void HlsSubtitleDownloader::fail(const QString &message)
{
    if (!m_active)
        return;
    m_active = false;
    ++m_generation;
    if (!m_reply.isNull()) {
        m_reply->abort();
        m_reply->deleteLater();
        m_reply = nullptr;
    }
    MVP_LOG_WARNING(lcHlsSubtitle) << "字幕下载失败" << message;
    emit finished(false, m_outputPath, message);
}

QString HlsSubtitleDownloader::mergeVttSegments(const QStringList &segments,
                                                QString *error)
{
    if (error != nullptr)
        error->clear();
    struct Cue
    {
        qint64 startMs = 0;
        QString block;
    };
    QList<Cue> cues;
    QSet<QString> seen;
    for (const QString &raw : segments) {
        const QString text = simplifyNewlines(raw);
        if (!text.contains(QLatin1String("-->")))
            continue;
        const qint64 offset = timestampMapOffsetMs(text);
        QStringList blocks = text.split(QStringLiteral("\n\n"), Qt::SkipEmptyParts);
        for (QString block : blocks) {
            block = block.trimmed();
            if (block.isEmpty() || !block.contains(QLatin1String("-->")))
                continue;
            // 分片头部的 WEBVTT/X-TIMESTAMP-MAP 可能和首条 cue 在同一个块里，
            // 先剥掉协议行，再处理真正的时间行。
            QStringList lines = block.split(QLatin1Char('\n'));
            QStringList kept;
            for (const QString &line : lines) {
                const QString trimmed = line.trimmed();
                if (trimmed == QLatin1String("WEBVTT")
                    || trimmed.startsWith(QLatin1String("X-TIMESTAMP-MAP"))
                    || trimmed.startsWith(QLatin1String("NOTE"))) {
                    continue;
                }
                kept.append(line);
            }
            block = kept.join(QLatin1Char('\n')).trimmed();
            if (!block.contains(QLatin1String("-->")))
                continue;
            const QString shifted = shiftCueBlock(block, offset);
            if (shifted.isEmpty())
                continue;
            const qint64 start = cueStartMs(shifted);
            if (start < 0)
                continue;
            if (seen.contains(shifted))
                continue;
            seen.insert(shifted);
            cues.append({start, shifted});
        }
    }
    if (cues.isEmpty()) {
        if (error != nullptr)
            *error = QObject::tr("没有解析出有效字幕 cue");
        return QString();
    }
    std::stable_sort(cues.begin(), cues.end(), [](const Cue &a, const Cue &b) {
        return a.startMs < b.startMs;
    });
    QStringList out;
    out.reserve(cues.size());
    for (const auto &cue : cues)
        out.append(cue.block);
    return QStringLiteral("WEBVTT\n\n") + out.join(QStringLiteral("\n\n"))
        + QLatin1Char('\n');
}
