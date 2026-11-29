/// @file HlsPlaylist.cpp
/// @brief HLS 播放列表解析、分片时间轴定位与代理地址重写。
#include "stream/HlsPlaylist.h"
#include "media/MediaItem.h"
#include "net/NetLimits.h"
#include "util/Logging.h"
#include "util/NetworkAddressPolicy.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QHash>
#include <QLoggingCategory>
#include <QObject>
#include <QRegularExpression>
#include <QStringList>

Q_LOGGING_CATEGORY(lcHlsPlaylist, "mvp.hls.playlist")

namespace {
// UTF-8 BOM 解码后会变成 U+FEFF，`trimmed()` 不会删它。带 BOM 时首行
// 变成 `\uFEFF#EXTM3U`，既不是注释也不是合法相对 URI，重写会把整份
// 播放列表判成非法分片并返回 502，所以在解析和重写入口统一剥掉。
QString decodePlaylist(const QByteArray &body)
{
    QString source = QString::fromUtf8(body);
    if (source.startsWith(QChar(0xFEFF)))
        source.remove(0, 1);
    return source;
}

/// 从 #EXT-X-STREAM-INF 行里取属性；属性值可能带引号，也可能不带。
QString playlistAttribute(const QString &line, const QString &name)
{
    // 这里按调用构造正则：解析只发生在 master 加载时，不值得为了微小开销
    // 引入可变的全局正则缓存，避免代理线程和测试线程同时解析时的竞态。
    const QRegularExpression pattern(
        QStringLiteral("%1=(?:\"([^\"]*)\"|([^,\\s]*))")
            .arg(QRegularExpression::escape(name)));
    const QRegularExpressionMatch match = pattern.match(line);
    if (!match.hasMatch())
        return {};
    return match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
}

/// @brief 去掉属性值两侧的可选引号。
/// @note #EXT-X-BASE 不是标准 HLS 标签，但部分站点会写成带引号的形式；
///       解析、变体枚举和重写必须使用同一套去引号规则，否则同一份列表
///       在播放器侧可用、在重写侧却被判成非 HTTP(S) 地址。
QString unquotedValue(const QString &value)
{
    const QString trimmed = value.trimmed();
    if (trimmed.size() >= 2 && trimmed.startsWith(QLatin1Char('"'))
        && trimmed.endsWith(QLatin1Char('"'))) {
        return trimmed.mid(1, trimmed.size() - 2);
    }
    return trimmed;
}
} // namespace

namespace {
/// 解析 BYTERANGE 的值：`length@offset` 或只写 `length`（偏移由上一段推进）。
bool parseByteRange(const QString &value, qint64 *length, qint64 *offset, bool *hasOffset)
{
    const QString trimmed = value.trimmed();
    if (trimmed.isEmpty())
        return false;
    const int at = trimmed.indexOf(QLatin1Char('@'));
    bool ok = false;
    const qint64 parsedLength =
        (at >= 0 ? trimmed.left(at) : trimmed).toLongLong(&ok);
    if (!ok || parsedLength <= 0)
        return false;
    *length = parsedLength;
    *hasOffset = at >= 0;
    if (at >= 0) {
        const qint64 parsedOffset = trimmed.mid(at + 1).toLongLong(&ok);
        if (!ok || parsedOffset < 0)
            return false;
        *offset = parsedOffset;
    }
    return true;
}

/// 默认 IV：AES-128 未显式给出 IV 时，按 HLS 规范用媒体序号构造。
QByteArray defaultIvForSequence(qint64 sequence)
{
    QByteArray iv(16, '\0');
    for (int i = 15; i >= 0 && sequence > 0; --i) {
        iv[i] = static_cast<char>(sequence & 0xFF);
        sequence >>= 8;
    }
    return iv;
}

const QRegularExpression kKeyMethod(QStringLiteral("METHOD=([^,\\s]+)"));
const QRegularExpression kKeyFormat(
    QStringLiteral("KEYFORMAT=(?:\"([^\"]*)\"|([^,\\s]*))"));
const QRegularExpression kKeyIv(
    QStringLiteral("IV=(0[xX][0-9A-Fa-f]+|[0-9A-Fa-f]+)"));
const QRegularExpression kKeyUri(
    QStringLiteral("URI\\s*=\\s*(?:\"([^\"]*)\"|([^,\\s]*))"));

QString keyFormatAttribute(const QString &line)
{
    const QRegularExpressionMatch match = kKeyFormat.match(line);
    if (!match.hasMatch())
        return QString();
    return match.captured(1).isEmpty() ? match.captured(2).trimmed()
                                       : match.captured(1).trimmed();
}

QString keyUriAttribute(const QString &line)
{
    const QRegularExpressionMatch match = kKeyUri.match(line);
    if (!match.hasMatch())
        return QString();
    return match.captured(1).isEmpty() ? match.captured(2).trimmed()
                                       : match.captured(1).trimmed();
}

/// 解析 16 字节 IV；支持 0x 前缀和裸 32 位十六进制。
bool parseKeyIv(const QString &value, QByteArray *iv, QString *error)
{
    QString hex = value.trimmed();
    if (hex.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        hex = hex.mid(2);
    if (hex.size() != 32
        || !QRegularExpression(QStringLiteral("^[0-9A-Fa-f]{32}$")).match(hex).hasMatch()) {
        if (error != nullptr)
            *error = QObject::tr("EXT-X-KEY 的 IV 不是 16 字节十六进制");
        return false;
    }
    const QByteArray parsed = QByteArray::fromHex(hex.toLatin1());
    if (parsed.size() != 16) {
        if (error != nullptr)
            *error = QObject::tr("EXT-X-KEY 的 IV 解析失败");
        return false;
    }
    *iv = parsed;
    return true;
}
} // namespace

/// @brief 解析一条 #EXT-X-KEY 或 #EXT-X-SESSION-KEY。
/// @note 只接受 HTTP(S) 的 identity AES-128；file/UNC/data 等地址直接失败，
///       防止播放列表把密钥请求引到本机或局域网。
HlsPlaylist::Key HlsPlaylist::parseKeyLine(const QString &line, const QUrl &baseUrl)
{
    Key result;
    const QRegularExpressionMatch methodMatch = kKeyMethod.match(line);
    if (!methodMatch.hasMatch() || methodMatch.captured(1).trimmed().isEmpty()) {
        result.error = QObject::tr("EXT-X-KEY 缺少 METHOD");
        return result;
    }
    result.method = methodMatch.captured(1).trimmed().toUpper();
    if (result.method == QLatin1String("NONE"))
        return result;
    if (result.method != QLatin1String("AES-128")) {
        result.unsupported = result.method;
        return result;
    }

    const QString keyFormat = keyFormatAttribute(line);
    if (!keyFormat.isEmpty()
        && keyFormat.compare(QLatin1String("identity"), Qt::CaseInsensitive) != 0) {
        result.method = QStringLiteral("%1/%2").arg(result.method, keyFormat);
        result.unsupported = result.method;
        return result;
    }

    const QString uri = keyUriAttribute(line);
    if (uri.isEmpty()) {
        result.error = QObject::tr("AES-128 的 EXT-X-KEY 缺少 URI");
        return result;
    }
    result.url = baseUrl.resolved(QUrl(uri));
    if (!NetworkAddressPolicy::isHttpMediaUrl(result.url)) {
        result.error = QObject::tr("EXT-X-KEY 的 URI 不是 HTTP(S)：%1").arg(uri.left(160));
        return result;
    }

    const QRegularExpressionMatch ivMatch = kKeyIv.match(line);
    if (ivMatch.hasMatch() && !parseKeyIv(ivMatch.captured(1), &result.iv, &result.error))
        return result;

    result.enabled = true;
    return result;
}


/// @brief 解析媒体播放列表，建立分片地址与起始时间轴。
/// @param body 播放列表原文。
/// @param playlistUrl 播放列表 URL，用于解析相对地址和 BASE。
/// @return 解析成功返回 Info；无分片、分片超限或全为非 HTTP(S) 资源时返回空。
/// @note 只有带 EXTINF 的行才被当作分片；master 列表的变体地址会被跳过。
///       BYTERANGE 与非 HTTP(S) 分片会关闭预取，避免重复下载或越权访问。
QSharedPointer<HlsPlaylist::Info> HlsPlaylist::parse(const QByteArray &body,
                                                    const QUrl &playlistUrl)
{
    MediaParseOptions options;
    options.requireExtinf = true;
    auto media = parseMedia(body, playlistUrl, options);
    if (!media)
        return {};
    QList<QUrl> segments;
    QList<qint64> starts;
    for (const MediaSegment &segment : std::as_const(media->segments)) {
        if (segment.initSegment)
            continue;
        segments.append(segment.url);
        starts.append(segment.startMs);
    }
    if (segments.isEmpty())
        return {};

    auto info = QSharedPointer<Info>::create();
    info->source = playlistUrl;
    info->segments = segments;
    info->starts = starts;
    info->totalMs = media->totalMs;
    info->lastUsedMs = QDateTime::currentMSecsSinceEpoch();
    // 带 BYTERANGE 的播放列表无法只靠 URL 缓存整段，直接关掉预取，避免重复下载。
    info->prefetchable = !media->hasByteRange && !media->hasNonHttp;
    return info;
}

/// @brief 共享的媒体列表结构解析，供播放代理与下载任务复用。
/// @param options 控制是否要求 EXTINF、严格程度以及 KEY 解析回调。
/// @param error 严格模式下返回失败原因。
QSharedPointer<HlsPlaylist::MediaInfo> HlsPlaylist::parseMedia(
    const QByteArray &body, const QUrl &playlistUrl, const MediaParseOptions &options,
    QString *error)
{
    if (error != nullptr)
        error->clear();

    const QString source = decodePlaylist(body);
    QStringList lines = source.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }

    auto info = QSharedPointer<MediaInfo>::create();
    info->source = playlistUrl;
    info->base = playlistUrl;
    Key currentKey = options.initialKey;
    QByteArray pendingRange;
    qint64 pendingRangeLength = 0;
    qint64 pendingRangeOffset = 0;
    bool pendingRangeImplicit = false;
    QUrl lastRangeUri;
    qint64 nextRangeOffset = 0;
    bool hasPendingRange = false;
    double pendingDuration = -1.0;
    bool hasMediaSegment = false;

    auto fail = [error](const QString &message) -> QSharedPointer<MediaInfo> {
        MVP_LOG_DEBUG(lcHlsPlaylist) << "HLS 播放列表解析失败" << message;
        if (error != nullptr)
            *error = message;
        return {};
    };

    for (const QString &raw : std::as_const(lines)) {
        const QString line = raw.trimmed();
        if (line.isEmpty())
            continue;

        if (line.startsWith(QLatin1String("#EXT-X-BASE:"))) {
            const QString value = unquotedValue(
                line.mid(QStringLiteral("#EXT-X-BASE:").size()));
            const QUrl next = info->base.resolved(QUrl(value));
            const bool accepted = options.strict
                ? (!value.isEmpty() && NetworkAddressPolicy::isHttpMediaUrl(next))
                : next.isValid();
            if (!accepted) {
                if (options.strict)
                    return fail(QObject::tr("播放列表的基础地址无效"));
                continue;
            }
            info->base = next;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXTINF:"))) {
            const QString value =
                line.mid(QStringLiteral("#EXTINF:").size()).section(QLatin1Char(','), 0, 0);
            bool ok = false;
            const double seconds = value.trimmed().toDouble(&ok);
            pendingDuration = ok && seconds > 0.0 ? seconds : -1.0;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-ENDLIST"))) {
            info->hasEndList = true;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-PLAYLIST-TYPE:"))) {
            info->playlistType =
                line.mid(QStringLiteral("#EXT-X-PLAYLIST-TYPE:").size()).trimmed().toUpper();
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-MEDIA-SEQUENCE:"))) {
            const QString value =
                line.mid(QStringLiteral("#EXT-X-MEDIA-SEQUENCE:").size()).trimmed();
            bool ok = false;
            const qint64 sequence = value.toLongLong(&ok);
            if (!ok || sequence < 0) {
                if (options.strict)
                    return fail(QObject::tr("EXT-X-MEDIA-SEQUENCE 无效：%1").arg(value));
                continue;
            }
            // 媒体序号只能出现在首个分片之前；分片开始后回改会导致默认 IV 错位。
            if (!hasMediaSegment)
                info->mediaSequence = sequence;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-SESSION-KEY"))
            || line.startsWith(QLatin1String("#EXT-X-KEY"))) {
            if (!options.keyParser)
                continue;
            const Key parsed = options.keyParser(line, info->base);
            if (!parsed.error.isEmpty()) {
                if (options.strict)
                    return fail(parsed.error);
                continue;
            }
            const QString method = parsed.method.trimmed().toUpper();
            if (method == QLatin1String("NONE")) {
                currentKey = Key();
            } else if (parsed.enabled) {
                currentKey = parsed;
                currentKey.unsupported.clear();
            } else if (!currentKey.enabled) {
                // 多个 KEYFORMAT 并存时 identity AES-128 优先；只有当前段
                // 没有可用 identity key 时才把不支持的方式留到分片处报错。
                currentKey = Key();
                currentKey.unsupported = method;
            }
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-BYTERANGE:"))) {
            const QString value =
                line.mid(QStringLiteral("#EXT-X-BYTERANGE:").size()).trimmed();
            qint64 length = 0;
            qint64 offset = nextRangeOffset;
            bool hasOffset = false;
            if (!parseByteRange(value, &length, &offset, &hasOffset)) {
                if (options.strict)
                    return fail(QObject::tr("分片字节范围格式无效：%1").arg(value));
                continue;
            }
            // 省略 @offset 时不能在这里固定成上一段结束位置：规范要求
            // “上一段必须是同一资源的子范围”才可继承；真正 URI 要到下一行
            // 才知道，先记下隐式标记，等解析到分片地址再决定用 offset 还是 0。
            pendingRangeLength = length;
            pendingRangeOffset = offset;
            pendingRangeImplicit = !hasOffset;
            hasPendingRange = true;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-MAP:"))) {
            const QString uri = playlistAttribute(line, QStringLiteral("URI")).trimmed();
            if (uri.isEmpty())
                continue;
            const QUrl mapUrl = info->base.resolved(QUrl(uri));
            const bool mapOk = options.strict
                ? NetworkAddressPolicy::isHttpMediaUrl(mapUrl)
                : mapUrl.isValid();
            if (!mapOk) {
                if (options.strict)
                    return fail(QObject::tr("初始化分片地址无效"));
                continue;
            }
            const QString rangeValue =
                playlistAttribute(line, QStringLiteral("BYTERANGE")).trimmed();
            QByteArray mapRange;
            if (!rangeValue.isEmpty()) {
                qint64 length = 0;
                qint64 offset = 0;
                bool hasOffset = false;
                if (!parseByteRange(rangeValue, &length, &offset, &hasOffset)) {
                    if (options.strict)
                        return fail(QObject::tr("初始化分片字节范围无效：%1")
                                        .arg(rangeValue));
                } else {
                    mapRange = QByteArray("bytes=") + QByteArray::number(offset)
                        + QByteArray("-") + QByteArray::number(offset + length - 1);
                }
            }
            if (info->segments.size() >= NetLimits::kPlaylistSegments) {
                return fail(QObject::tr("分片数量超过 %1 上限").arg(NetLimits::kPlaylistSegments));
            }
            MediaSegment map;
            map.url = mapUrl;
            map.range = mapRange;
            map.initSegment = true;
            info->segments.append(map);
            info->fragmentedMp4 = true;
            continue;
        }

        if (line.startsWith(QLatin1Char('#')))
            continue;

        if (options.requireExtinf && pendingDuration < 0.0)
            continue; // 这是 master playlist 的变体地址，不是媒体分片

        const QUrl segmentUrl = info->base.resolved(QUrl(line));
        if (!NetworkAddressPolicy::isHttpMediaUrl(segmentUrl)) {
            if (options.strict)
                return fail(QObject::tr("分片地址无效：%1").arg(line));
            info->hasNonHttp = true;
            if (pendingDuration > 0.0)
                info->totalMs += qRound64(pendingDuration * 1000.0);
            pendingDuration = -1.0;
            pendingRange.clear();
            hasPendingRange = false;
            pendingRangeImplicit = false;
            pendingRangeLength = 0;
            pendingRangeOffset = 0;
            lastRangeUri.clear();
            nextRangeOffset = 0;
            continue;
        }

        if (!currentKey.unsupported.isEmpty()) {
            return fail(QObject::tr("该播放列表使用了 %1 加密，当前版本仅支持 AES-128 解密；"
                           "已取消，未生成损坏文件。")
                            .arg(currentKey.unsupported));
        }

        if (info->segments.size() >= NetLimits::kPlaylistSegments) {
            return fail(QObject::tr("分片数量超过 %1 上限").arg(NetLimits::kPlaylistSegments));
        }

        MediaSegment segment;
        segment.url = segmentUrl;
        qint64 segmentRangeOffset = 0;
        if (hasPendingRange) {
            // 隐式 offset 只有“上一段也是同一 URI 的子范围”时才继承；
            // 换到另一个资源时必须从 0 开始，否则会向新文件请求错误区间。
            segmentRangeOffset = pendingRangeImplicit
                ? (lastRangeUri == segmentUrl ? pendingRangeOffset : 0)
                : pendingRangeOffset;
            pendingRange = QByteArray("bytes=") + QByteArray::number(segmentRangeOffset)
                + QByteArray("-")
                + QByteArray::number(segmentRangeOffset + pendingRangeLength - 1);
        }
        segment.range = pendingRange;
        segment.startMs = info->totalMs;
        if (pendingDuration > 0.0)
            segment.durationSeconds = pendingDuration;
        segment.key = currentKey;
        if (segment.key.enabled && segment.key.iv.isEmpty())
            segment.key.iv = defaultIvForSequence(info->mediaSequence);
        // 媒体序号按每个媒体分片递增；EXT-X-MAP 不计入序号，默认 IV 才能
        // 与服务器端加密时使用的 sequence number 对齐。
        ++info->mediaSequence;
        hasMediaSegment = true;
        if (segmentUrl.path().endsWith(QLatin1String(".m4s"), Qt::CaseInsensitive)
            || segmentUrl.path().endsWith(QLatin1String(".m4f"), Qt::CaseInsensitive)) {
            info->fragmentedMp4 = true;
        }
        if (hasPendingRange) {
            info->hasByteRange = true;
            lastRangeUri = segmentUrl;
            nextRangeOffset = segmentRangeOffset + pendingRangeLength;
            hasPendingRange = false;
        } else {
            // 上一段不是 BYTERANGE 子范围时，下一段即使省略 offset 也不能
            // 继承旧偏移，必须从 0 开始。
            lastRangeUri.clear();
            nextRangeOffset = 0;
        }
        info->segments.append(segment);
        if (pendingDuration > 0.0)
            info->totalMs += qRound64(pendingDuration * 1000.0);
        pendingRange.clear();
        pendingDuration = -1.0;
    }
    return info;
}

/// @brief 计算分片结构指纹。
/// @param segments 共享解析出的完整分片列表，包含 fMP4 的初始化段。
/// @param fragmentedMp4 是否为 fMP4 结构。
/// @return SHA-1 十六进制指纹；同一份分片结构必须得到同一个值。
/// @note 分片地址只取稳定身份，忽略 token/sign/expire 这类会轮换的查询参数；
///       BYTERANGE、KEY 与容器类型必须参与，否则重新切片或换加密方式后
///       旧前缀会被错误拼接到新时间线。
QString HlsPlaylist::fingerprint(const QList<MediaSegment> &segments, bool fragmentedMp4)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    hash.addData(fragmentedMp4 ? "fmp4|" : "ts|");
    hash.addData(QByteArray::number(segments.size()));
    hash.addData("|");
    for (const MediaSegment &segment : segments) {
        hash.addData(identityUrlWithoutVolatileQuery(segment.url).toUtf8());
        hash.addData("|");
        hash.addData(segment.range);
        hash.addData("|");
        if (segment.key.enabled) {
            hash.addData(segment.key.method.toUtf8());
            hash.addData("|");
            hash.addData(segment.key.url.toString(QUrl::FullyEncoded).toUtf8());
            hash.addData("|");
            hash.addData(segment.key.iv.toHex());
        } else {
            hash.addData("clear");
        }
        hash.addData("|");
    }
    return QString::fromLatin1(hash.result().toHex());
}

/// @brief 二分查找给定播放位置所在的分片下标。
/// @param info 已解析的播放列表。
/// @param positionMs 播放位置（毫秒）。
/// @return 分片下标；无分片时返回 -1，越界时夹到首/尾分片。
int HlsPlaylist::segmentIndexAt(const Info &info, qint64 positionMs)
{
    if (info.starts.isEmpty())
        return -1;
    if (positionMs <= info.starts.first())
        return 0;
    if (positionMs >= info.starts.last())
        return info.starts.size() - 1;

    int low = 0;
    int high = info.starts.size(); // 上界取不到
    while (low + 1 < high) {
        const int mid = (low + high) / 2;
        if (info.starts.at(mid) <= positionMs)
            low = mid;
        else
            high = mid;
    }
    return low;
}

/// @brief 判断主列表与媒体列表是否属于同一预取作用域。
/// @param a 第一个 URL。
/// @param b 第二个 URL。
/// @return 同协议、同主机、同端口且目录相同（或仅多一级常见码率/音轨子目录）时为 true。
/// @note 只允许父目录 + 一级变体子目录的形态，防止把另一部片的索引当成当前片分片。
bool HlsPlaylist::sameScope(const QUrl &a, const QUrl &b)
{
    if (a.scheme().compare(b.scheme(), Qt::CaseInsensitive) != 0)
        return false;
    if (a.host().compare(b.host(), Qt::CaseInsensitive) != 0)
        return false;
    const int portA = a.port() >= 0 ? a.port()
                                    : (a.scheme().compare(QLatin1String("https"),
                                                         Qt::CaseInsensitive) == 0 ? 443 : 80);
    const int portB = b.port() >= 0 ? b.port()
                                    : (b.scheme().compare(QLatin1String("https"),
                                                         Qt::CaseInsensitive) == 0 ? 443 : 80);
    if (portA != portB)
        return false;

    const auto directory = [](const QUrl &url) {
        const QString path = url.path();
        const int slash = path.lastIndexOf(QLatin1Char('/'));
        return slash >= 0 ? path.left(slash + 1) : QStringLiteral("/");
    };
    const QString left = directory(a);
    const QString right = directory(b);
    // 只认完全相同目录。主列表与媒体列表同目录时仍能回退预取；
    // /videos/2024/ 与 /videos/2024/other/ 这种父子目录不能再共用，
    // 否则会把另一部片的索引当成当前片的分片。
    if (left == right)
        return true;

    const QString &shorter = left.size() < right.size() ? left : right;
    const QString &longer = left.size() < right.size() ? right : left;
    if (shorter == QLatin1String("/") || !longer.startsWith(shorter))
        return false;

    // 只允许“主列表在父目录、媒体列表在直接的码率/音轨子目录”。
    // 子目录名必须是 hls 常见的变体名，避免把 /videos/2024/other/ 这种
    // 任意内容目录也当成同一部片的清晰度目录。
    const QString tail = longer.mid(shorter.size());
    if (tail.isEmpty() || !tail.endsWith(QLatin1Char('/')))
        return false;
    const QString component = tail.left(tail.size() - 1);
    if (component.isEmpty() || component.contains(QLatin1Char('/')))
        return false;
    static const QRegularExpression variantDir(
        QStringLiteral("^(?:\\d{3,4}[pP]?|\\d{3,4}[kK]|hd|sd|uhd|4k|8k|audio|video|hls|mp4|fmp4|"
                       "chunklist|chunks?|segments?|index|playlist|streams?|level|bitrate|"
                       "media|main|v\\d+)$"),
        QRegularExpression::CaseInsensitiveOption);
    return variantDir.match(component).hasMatch();
}

/// @brief 解析 master 中的视频码率变体，供播放区域码率栏展示和选择。
/// @param body master 正文。
/// @param playlistUrl master 地址，用于解析相对子列表。
/// @return 有效 HTTP(S) 子列表的变体列表；序号保留原始文件顺序。
QList<HlsPlaylist::Variant> HlsPlaylist::variants(const QByteArray &body,
                                                  const QUrl &playlistUrl)
{
    const QString source = decodePlaylist(body);
    QStringList lines = source.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }

    QUrl base = playlistUrl;
    QList<Variant> result;
    int variantIndex = -1;
    bool pending = false;
    Variant current;

    for (const QString &raw : std::as_const(lines)) {
        const QString line = raw.trimmed();
        if (line.isEmpty())
            continue;

        if (line.startsWith(QLatin1String("#EXT-X-BASE:"))) {
            const QString value = unquotedValue(
                line.mid(QStringLiteral("#EXT-X-BASE:").size()));
            const QUrl next = base.resolved(QUrl(value));
            if (next.isValid())
                base = next;
            continue;
        }

        if (line.startsWith(QLatin1String("#EXT-X-STREAM-INF:"))) {
            ++variantIndex;
            current = Variant();
            current.index = variantIndex;
            const QString bandwidth = playlistAttribute(line, QStringLiteral("BANDWIDTH"));
            bool bandwidthOk = false;
            current.bandwidth = bandwidth.toInt(&bandwidthOk);
            if (!bandwidthOk)
                current.bandwidth = 0;
            current.resolution = playlistAttribute(line, QStringLiteral("RESOLUTION"));
            current.codecs = playlistAttribute(line, QStringLiteral("CODECS"));
            current.audioGroup = playlistAttribute(line, QStringLiteral("AUDIO"));
            pending = true;
            continue;
        }

        if (!pending)
            continue;
        if (line.startsWith(QLatin1Char('#')))
            continue;

        const QUrl uri = base.resolved(QUrl(line));
        if (NetworkAddressPolicy::isHttpMediaUrl(uri)) {
            current.uri = uri;
            result.append(current);
        }
        pending = false;
    }
    return result;
}

/// @brief 把播放列表中的分片、KEY、MAP、MEDIA 等 URI 全部改写为本地代理地址。
/// @param body 原始播放列表。
/// @param playlistUrl 播放列表 URL，用于解析相对地址。
/// @param proxyFor 将远端绝对 URL 转成本地代理目录 URL 的回调。
/// @param error 失败原因输出，可为空。
/// @return 改写后的播放列表；遇到非 HTTP(S) 资源或代理建立失败时返回空。
/// @note 保留原换行风格；同一 URL 只建立一次代理并复用；引号形式的 URI 会连引号一起替换。
QByteArray HlsPlaylist::rewrite(const QByteArray &body, const QUrl &playlistUrl,
                                const ProxyResolver &proxyFor, QString *error)
{
    if (error != nullptr)
        error->clear();

    const QString source = decodePlaylist(body);
    const bool crlf = source.contains(QLatin1String("\r\n"));
    QStringList lines = source.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    for (QString &line : lines) {
        if (line.endsWith(QLatin1Char('\r')))
            line.chop(1);
    }

    QUrl base = playlistUrl;
    QHash<QString, QString> tokenCache;
    QString failure;

    auto proxyForSegment = [&base, &proxyFor, &tokenCache, &failure](const QString &raw) -> QString {
        const QString uri = raw.trimmed();
        if (uri.isEmpty())
            return raw;

        const QUrl absolute = base.resolved(QUrl(uri));
        if (!NetworkAddressPolicy::isHttpMediaUrl(absolute)) {
            failure = QObject::tr("播放列表包含非 HTTP(S) 资源：%1").arg(uri.left(160));
            return QString();
        }

        const QString key = absolute.toString(QUrl::FullyEncoded);
        if (tokenCache.contains(key))
            return tokenCache.value(key);

        const QUrl proxy = proxyFor(absolute);
        if (!proxy.isValid()) {
            failure = QObject::tr("无法为播放列表资源建立本地代理：%1").arg(uri.left(160));
            return QString();
        }

        // proxyUrlFor 返回的是“目录”形式（/stream/<token>/）。如果把整个分片地址
        // 直接换成这个目录，FFmpeg 会把同一个目录当成所有分片反复请求，最终报
        // “URL ... is not in allowed_segment_extensions”。必须把分片文件名带回路径，
        // 再由 StreamProxy 把后缀拼到 token 对应的绝对地址上。
        QString value = proxy.toString(QUrl::FullyEncoded);
        const QString fileName = absolute.fileName(QUrl::FullyEncoded);
        if (!fileName.isEmpty())
            value += fileName;
        const QString query = absolute.query(QUrl::FullyEncoded);
        if (!query.isEmpty())
            value += QLatin1Char('?') + query;
        tokenCache.insert(key, value);
        return value;
    };

    // URI 属性既可能带引号也可能不带引号，两种写法都要识别并改写；
    // 仅匹配带引号的形式会让 URI=file:///... 绕过代理。
    static const QRegularExpression uriAttribute(
        QStringLiteral("URI=(?:\"([^\"]*)\"|([^,\\s]*))"));
    for (QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;

        if (!trimmed.startsWith(QLatin1Char('#'))) {
            line = proxyForSegment(trimmed);
            if (!failure.isEmpty())
                break;
            continue;
        }

        if (trimmed.startsWith(QLatin1String("#EXT-X-BASE:"))) {
            const QString value = unquotedValue(
                trimmed.mid(QStringLiteral("#EXT-X-BASE:").size()));
            const QUrl next = base.resolved(QUrl(value));
            if (!NetworkAddressPolicy::isHttpMediaUrl(next)) {
                failure = QObject::tr("播放列表的 BASE 不是 HTTP(S)：%1").arg(value.left(160));
                break;
            }
            base = next;
            line = trimmed;
            continue;
        }

        if (!trimmed.contains(QLatin1String("URI=")))
            continue;

        // #EXT-X-KEY / #EXT-X-MAP / #EXT-X-MEDIA / LL-HLS 的 PART 等都带 URI 属性，
        // 不重写的话播放器会直接去 CDN 取 key/init 段，丢掉 Referer/Cookie。
        QString rewritten;
        int last = 0;
        QRegularExpressionMatchIterator it = uriAttribute.globalMatch(line);
        while (it.hasNext()) {
            const QRegularExpressionMatch match = it.next();
            const bool quoted = match.capturedStart(1) >= 0;
            const int valueStart = quoted ? match.capturedStart(1) : match.capturedStart(2);
            const int valueEnd = quoted ? match.capturedEnd(1) : match.capturedEnd(2);
            const QString rawValue = quoted ? match.captured(1) : match.captured(2);
            // capturedStart 指向引号内的内容；替换时必须连原引号一起吃掉，
            // 否则会拼出 URI=""http://..."" 这种双引号。
            const int replaceStart = quoted ? valueStart - 1 : valueStart;
            const int replaceEnd = quoted ? valueEnd + 1 : valueEnd;
            rewritten += line.mid(last, replaceStart - last);
            const QString newValue = proxyForSegment(rawValue);
            if (!failure.isEmpty())
                break;
            if (quoted)
                rewritten += QLatin1Char('"') + newValue + QLatin1Char('"');
            else
                rewritten += newValue;
            last = replaceEnd;
        }
        if (!failure.isEmpty())
            break;
        rewritten += line.mid(last);
        line = rewritten;
    }

    if (!failure.isEmpty()) {
        if (error != nullptr)
            *error = failure;
        return {};
    }
    return lines.join(crlf ? QStringLiteral("\r\n") : QStringLiteral("\n")).toUtf8();
}
