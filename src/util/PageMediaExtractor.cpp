#include "util/PageMediaExtractor.h"

#include "util/HtmlText.h"
#include "util/MediaExtensions.h"
#include "util/NetworkAddressPolicy.h"

#include <QRegularExpression>
#include <QStringList>

namespace {

/// 网页里的播放地址常写成 &#x2F; 这种数字实体，或 JSON 里的 \/
/// 转义；不还原会让 QUrl 解析出坏路径。
QString decodeCandidate(const QString &raw)
{
    QString candidate = HtmlText::decodeEntities(raw, HtmlTextPolicy{1, false, true, true});
    candidate.replace(QStringLiteral("\\/"), QStringLiteral("/"));
    candidate.replace(QStringLiteral("\\u0026"), QStringLiteral("&"));
    candidate.replace(QStringLiteral("\\x26"), QStringLiteral("&"));
    // 有些站把整条直链塞进 url= 参数并整段 percent 编码（`url=https%3A%2F%2F...`）。
    // 只在这种“编码过的协议头”出现时还原，并从 http 处截断，避免把路径里
    // 正常的 %2F 也解成斜杠、或把 /go?url= 这类跳板前缀当成地址的一部分。
    if (candidate.contains(QLatin1String("%3A%2F%2F"), Qt::CaseInsensitive)) {
        const QString decoded = QUrl::fromPercentEncoding(candidate.toUtf8());
        const int httpAt = decoded.indexOf(QLatin1String("http"), 0,
                                          Qt::CaseInsensitive);
        if (httpAt >= 0)
            candidate = decoded.mid(httpAt);
    }
    return candidate.trimmed();
}

/// 语料实测出的两类假地址：文件选择框的 accept 类型串（`audio/*,.mp3,.wav`）
/// 和两条地址被拼接成一串（`https://a.examplehttps://cdn/x.mp3`）。它们都
/// 带媒体后缀，但请求出去只会 404，必须在进入网络之前排掉。
bool plausibleCandidate(const QString &candidate)
{
    /// 逗号和星号只出现在 MIME 类型清单里，真实媒体地址不会带它们；
    /// 不能用 "video/" 这类片段过滤，相对路径 `../video/a.mp4` 里也有。
    static const QStringList rejectFragments = {
        QStringLiteral(","),
        QStringLiteral("*"),
    };
    for (const QString &fragment : rejectFragments) {
        if (candidate.contains(fragment))
            return false;
    }
    if (candidate.contains(QLatin1Char(' ')) || candidate.contains(QLatin1Char('\t')))
        return false;
    const int first = candidate.indexOf(QLatin1String("http"), 0, Qt::CaseInsensitive);
    if (first >= 0
        && candidate.indexOf(QLatin1String("http"), first + 4, Qt::CaseInsensitive) >= 0) {
        return false;
    }
    return true;
}

} // namespace

QUrl PageMediaExtractor::extractMediaUrl(const QString &html, const QUrl &base)
{
    if (html.isEmpty())
        return QUrl();

    // 只在地址里找带媒体后缀的字符串；页面里还有大量普通 http 链接，
    // 不能把导航栏、广告位或封面图当成播放源。
    // 音频后缀必须和视频后缀写在同一张表里：音乐站的 <audio>、og:audio 和
    // 播放器配置给的都是 mp3/m4a/flac 一类地址，缺了音频后缀一个都抓不到。
    static const QStringList patterns = [] {
        const QString suffix = QStringLiteral(
            "m3u8|mpd|mp3|m4a|aac|flac|wav|ogg|oga|opus|wma|ape"
            "|mp4|m4v|mov|flv|webm|mkv|ts");
        QStringList list;
        // OpenGraph 视频/音频声明。
        list << QStringLiteral(
            "property=[\"']og:(?:video|audio)(?::url|:secure_url)?[\"'][^>]*content=[\"']([^\"']+)[\"']");
        list << QStringLiteral(
            "content=[\"']([^\"']+)[\"'][^>]*property=[\"']og:(?:video|audio)(?::url|:secure_url)?[\"']");
        // 原生 video/audio/source 标签。
        list << QStringLiteral("<(?:video|audio)[^>]+src=[\"']([^\"']+)[\"']");
        list << QStringLiteral("<source[^>]+src=[\"']([^\"']+)[\"']");
        // DPlayer 一类播放器常写成 const vid = '...m3u8'。
        list << QStringLiteral("(?:const|let|var)\\s+[\\w$]+\\s*=\\s*[\"']"
                               "([^\"']+\\.(?:%1)[^\"']*)[\"']").arg(suffix);
        // 播放器配置对象：url: '...' / "playUrl": "..." / "audioUrl": "..."。
        list << QStringLiteral("[\"']?(?:playUrl|audioUrl|musicUrl|songUrl|videoUrl"
                               "|url|src|file|source|stream|vid|song|track|media)"
                               "[\"']?\\s*[:=]\\s*[\"']([^\"']+\\.(?:%1)[^\"']*)[\"']").arg(suffix);
        // 兜底：任何带媒体后缀的绝对地址。
        list << QStringLiteral("[\"']((?:https?:)?//[^\"']+\\.(?:%1)[^\"']*)[\"']").arg(suffix);
        // 兜底：站内相对地址。
        list << QStringLiteral("[\"']([^\"']+\\.(?:%1)[^\"']*)[\"']").arg(suffix);
        return list;
    }();

    for (const QString &pattern : patterns) {
        const QRegularExpression re(pattern, QRegularExpression::CaseInsensitiveOption);
        // 一个页面可能有多个 <source>/播放器配置；只取第一个匹配会让
        // “第一个是 blob:/广告地址、第二个才是 m3u8”的页面直接解析失败。
        QRegularExpressionMatchIterator matches = re.globalMatch(html);
        while (matches.hasNext()) {
            const QRegularExpressionMatch match = matches.next();
            const QString candidate = decodeCandidate(match.captured(1));
            if (candidate.isEmpty() || candidate.size() > 2048)
                continue;
            if (!plausibleCandidate(candidate))
                continue;
            const QUrl resolved = base.resolved(QUrl(candidate));
            // 只接受 http/https 且带明确媒体后缀：og:video 有时给的是播放页，
            // 把它再当成媒体地址会让播放器继续打开 HTML。
            if (NetworkAddressPolicy::isHttpMediaUrl(resolved)
                && MediaExtensions::isDirectLinkSuffix(MediaExtensions::suffixFromUrl(resolved))) {
                return resolved;
            }
        }
    }
    return QUrl();
}
