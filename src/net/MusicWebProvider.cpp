#include "net/MusicWebProvider.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "util/HtmlEncoding.h"
#include "util/HtmlText.h"
#include "util/Logging.h"
#include "util/MediaExtensions.h"
#include "util/PageMediaExtractor.h"

#include <QHash>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

#include <algorithm>

Q_LOGGING_CATEGORY(lcMusicWeb, "mvp.net.musicweb")

namespace {

/// 标题/锚文本多为双层转义（&amp;lt;），解码两轮并还原 &nbsp; 才不会留下实体。
const HtmlTextPolicy kTextPolicy{2, true, true, true};

/// 详情页并发数：串行抓时，慢站每条 3–5 秒，12 条就顶满源超时，后面的结果全丢。
constexpr int kDetailConcurrency = 3;
/// 一次搜索最多解析多少条详情页（仍不超过用户设的搜索条数）。
constexpr int kDetailBudgetMax = 20;
/// 探测期最多对几条音频地址做可播校验：校验会多发一次请求，只验第一条。
constexpr int kVerifyLimit = 1;
/// 可播校验只取首字节：够看状态码与 Content-Type，不下载整首。
constexpr qint64 kVerifyBytes = 64LL * 1024;

/// 比较站内地址时忽略 www. 前缀：大量站点的列表页在 www 域名、详情页在主域名。
QString normalizedHost(const QUrl &url)
{
    QString host = url.host().toLower();
    if (host.startsWith(QLatin1String("www.")))
        host.remove(0, 4);
    return host;
}

/// 搜索页里的导航词：这些锚文本不是歌曲条目，留着只会被当成“命中”。
bool isNavText(const QString &text)
{
    static const QSet<QString> nav = {
        QStringLiteral("首页"), QStringLiteral("登录"), QStringLiteral("注册"),
        QStringLiteral("更多"), QStringLiteral("下一页"), QStringLiteral("上一页"),
        QStringLiteral("全部"), QStringLiteral("排行榜"), QStringLiteral("歌手"),
        QStringLiteral("专辑"), QStringLiteral("分类"), QStringLiteral("搜索"),
        QStringLiteral("帮助"), QStringLiteral("关于"), QStringLiteral("联系我们"),
        QStringLiteral("版权声明"), QStringLiteral("客户端"), QStringLiteral("APP"),
        QStringLiteral("会员"), QStringLiteral("充值"), QStringLiteral("投稿"),
        QStringLiteral("上传"), QStringLiteral("评论"), QStringLiteral("收藏"),
        QStringLiteral("分享"), QStringLiteral("播放全部"), QStringLiteral("查看全部"),
        QStringLiteral("歌词"), QStringLiteral("最新"), QStringLiteral("热门"),
        QStringLiteral("推荐"), QStringLiteral("音乐"), QStringLiteral("歌单"),
        QStringLiteral("电台"), QStringLiteral("下载"), QStringLiteral("我的"),
        QStringLiteral("设置"), QStringLiteral("返回"), QStringLiteral("目录"),
    };
    return nav.contains(text);
}

/// 导航/列表类路径：命中它们会把“频道页”当成歌曲详情页。
bool isNavPath(const QString &path)
{
    const QString lower = path.toLower();
    static const QStringList fragments = {
        QStringLiteral("/about"), QStringLiteral("/login"), QStringLiteral("/register"),
        QStringLiteral("/help"), QStringLiteral("/contact"), QStringLiteral("/copyright"),
        QStringLiteral("/user"), QStringLiteral("/member"), QStringLiteral("/vip"),
        QStringLiteral("/tag"), QStringLiteral("/rank"), QStringLiteral("/top"),
        QStringLiteral("/news"), QStringLiteral("/comment"), QStringLiteral("/search"),
        QStringLiteral("/sort"), QStringLiteral("/category"), QStringLiteral("/singer"),
        QStringLiteral("/album"), QStringLiteral("/list"),
    };
    for (const QString &fragment : fragments) {
        if (lower.contains(fragment))
            return true;
    }
    return false;
}

/// 详情页特征：常见音乐站把歌曲页放在 /song /ting /play /music 等目录下。
bool isDetailPath(const QString &path)
{
    const QString lower = path.toLower();
    static const QStringList fragments = {
        QStringLiteral("song"), QStringLiteral("ting"), QStringLiteral("play"),
        QStringLiteral("music"), QStringLiteral("mp3"), QStringLiteral("audio"),
        QStringLiteral("gequ"), QStringLiteral("yinyue"), QStringLiteral("xq"),
        QStringLiteral("detail"), QStringLiteral("show"), QStringLiteral("id="),
    };
    for (const QString &fragment : fragments) {
        if (lower.contains(fragment))
            return true;
    }
    return false;
}

/// 清掉标题上的试听/下载尾巴和尾部括号补充，只留曲名与歌手。
QString cleanTitle(QString text)
{
    text = text.simplified();
    static const QRegularExpression bracket(
        QStringLiteral("\\s*[（(\\[【]\\s*(?:试听|在线试听|高清|无损|HQ|MP3|免费|完整版|铃声|官方)"
                       "\\s*[）)\\]】]"));
    text.remove(bracket);
    static const QStringList suffixes = {
        QStringLiteral("在线试听"), QStringLiteral("试听"), QStringLiteral("MP3下载"),
        QStringLiteral("MP3"), QStringLiteral("手机铃声"), QStringLiteral("铃声"),
        QStringLiteral("伴奏下载"), QStringLiteral("伴奏"), QStringLiteral("下载"),
    };
    for (const QString &suffix : suffixes) {
        if (text.endsWith(suffix)) {
            text.chop(suffix.size());
            text = text.trimmed();
        }
    }
    // 尾部残留的分隔符（“歌名 - ”）会在拆分时产生空段，这里一并削掉。
    static const QStringList tailChars = {
        QStringLiteral("-"), QStringLiteral("·"), QStringLiteral("|"),
    };
    bool chopped = true;
    while (chopped && !text.isEmpty()) {
        chopped = false;
        for (const QString &tail : tailChars) {
            if (text.endsWith(tail)) {
                text.chop(tail.size());
                text = text.trimmed();
                chopped = true;
                break;
            }
        }
    }
    return text;
}

/// 一段文本是否像“站点名/品牌名”，用于去掉“歌名 - 歌手 - 站点”里的尾巴。
bool looksLikeSiteName(const QString &text)
{
    static const QStringList markers = {
        QStringLiteral("网"),     QStringLiteral("音乐"), QStringLiteral("在线"),
        QStringLiteral("下载"),   QStringLiteral("试听"), QStringLiteral("MP3"),
        QStringLiteral("WWW"),    QStringLiteral("站"),   QStringLiteral("DJ"),
    };
    for (const QString &marker : markers) {
        if (text.contains(marker, Qt::CaseInsensitive))
            return true;
    }
    return false;
}

} // namespace

MusicWebProvider::MusicWebProvider(const SourceConfig &config, HttpClient *http,
                                   QObject *parent)
    : SearchProviderBase(parent)
    , m_config(config)
    , m_http(http)
{
}

/// @brief 站点根地址：取配置里搜索模板的 scheme/host，作为 Referer 与地址解析基准。
QUrl MusicWebProvider::origin() const
{
    const QUrl templateUrl(m_config.urlTemplate);
    QUrl origin = templateUrl;
    origin.setPath(QStringLiteral("/"));
    origin.setQuery(QString());
    origin.setFragment(QString());
    return origin;
}

void MusicWebProvider::search(const QString &keyword, int limit)
{
    ++m_generation;
    m_keyword = keyword.trimmed();
    m_limit = qBound(1, limit, 50);
    m_entries.clear();
    m_items.clear();
    m_slotState.clear();
    m_slotItems.clear();
    m_nextDetail = 0;
    m_inFlight = 0;
    m_flushCursor = 0;
    m_firstFailure.clear();
    m_done = false;
    // 详情页预算不再硬压到 12：搜索条数设到 20/30 时，源却只能出 12 条，
    // 用户看到的是“设了 30 条只回来 12 条”。上限放到 20，靠 3 路并发压时间。
    m_detailBudget = m_validationMode ? 2 : qMin(m_limit, kDetailBudgetMax);
    m_verifyBudget = m_validationMode ? kVerifyLimit : 0;

    if (m_config.urlTemplate.trimmed().isEmpty()) {
        finish(tr("网页型音乐源没填搜索地址"));
        return;
    }
    QString url = m_config.urlTemplate;
    url.replace(QStringLiteral("{keyword}"), QString::fromUtf8(QUrl::toPercentEncoding(m_keyword)));
    url.replace(QStringLiteral("{limit}"), QString::number(m_limit));
    const QUrl searchUrl(url);
    if (searchUrl.scheme() != QLatin1String("http")
        && searchUrl.scheme() != QLatin1String("https")) {
        finish(tr("网页型音乐源的搜索地址不是 http/https"));
        return;
    }
    m_origin = origin();
    m_searchUrl = searchUrl;
    MVP_LOG_INFO(lcMusicWeb) << "开始搜索" << m_keyword << "条数" << m_limit
                             << "详情预算" << m_detailBudget;
    fetchSearch();
}

void MusicWebProvider::fetchSearch()
{
    if (m_done || m_http == nullptr)
        return;
    QHash<QString, QString> headers;
    // 源配置里的 Cookie/UA 等自定义头要带上：需要登录的站没有凭据只会返回登录页。
    for (auto it = m_config.headers.constBegin(); it != m_config.headers.constEnd(); ++it)
        headers.insert(it.key(), it.value());
    headers.insert(QStringLiteral("Referer"), m_origin.toString());
    const quint64 generation = m_generation;
    QPointer<MusicWebProvider> self(this);
    m_http->fetch(
        m_searchUrl, QByteArray(), headers,
        [this, self, generation](QNetworkReply *reply) {
            if (self.isNull())
                return;
            if (m_done || generation != m_generation)
                return;
            if (reply == nullptr) {
                handleSearch(QString(), m_searchUrl, false, tr("搜索页请求没有发出去"));
                return;
            }
            const int status =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (!HttpClient::isHttpSuccess(reply)) {
                const QString error = HttpClient::describeError(reply);
                reply->deleteLater();
                handleSearch(QString(), m_searchUrl, false,
                             status == 404 ? tr("搜索地址 404，入口路径可能已经改版")
                                           : error);
                return;
            }
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
            // fetch 已手动跟随重定向，这里用最终地址解析相对链接
            const QUrl base = reply->url().isValid() ? reply->url() : m_searchUrl;
            reply->deleteLater();
            if (tooLarge) {
                handleSearch(QString(), base, false, tr("搜索页响应过大"));
                return;
            }
            handleSearch(HtmlEncoding::decode(raw), base, true, QString());
        },
        NetLimits::kHtmlBytes, m_origin);
}

void MusicWebProvider::handleSearch(const QString &html, const QUrl &base, bool ok,
                                    const QString &error)
{
    if (m_done)
        return;
    if (!ok) {
        finish(error.isEmpty() ? tr("搜索页打不开") : error);
        return;
    }
    m_entries = parseSearchPage(html, base, m_keyword, m_detailBudget);
    if (m_entries.isEmpty()) {
        finish(tr("搜索页没有解析到歌曲条目：入口地址可能不对，或站点搜索需要登录"));
        return;
    }
    if (m_http == nullptr) {
        finish(tr("没有可用的网络客户端"));
        return;
    }
    m_slotState.fill(0, m_entries.size());
    m_slotItems = QVector<MediaItem>(m_entries.size());
    m_nextDetail = 0;
    m_inFlight = 0;
    m_flushCursor = 0;
    pumpDetails();
}

/// @brief 按并发窗发起详情页请求；窗口空了才收尾，中途不再等待串行队列。
void MusicWebProvider::pumpDetails()
{
    if (m_done)
        return;
    while (m_inFlight < kDetailConcurrency && m_nextDetail < m_entries.size()
           && m_nextDetail < m_detailBudget) {
        fetchDetail(m_nextDetail);
        ++m_nextDetail;
    }
    const int scheduled = qMin(m_entries.size(), m_detailBudget);
    if (m_inFlight == 0 && m_nextDetail >= scheduled) {
        flushSlots();
        finish(QString());
    }
}

void MusicWebProvider::fetchDetail(int index)
{
    if (m_done || index < 0 || index >= m_entries.size())
        return;
    const QUrl detailUrl = m_entries.at(index).detailUrl;
    QHash<QString, QString> headers;
    for (auto it = m_config.headers.constBegin(); it != m_config.headers.constEnd(); ++it)
        headers.insert(it.key(), it.value());
    // Referer 用详情页自己而不是站点根：防盗链站点只认精确来源页，
    // 发根地址会被 403，探测就把可用源误判成不可用。
    headers.insert(QStringLiteral("Referer"), detailUrl.toString());
    ++m_inFlight;
    const quint64 generation = m_generation;
    QPointer<MusicWebProvider> self(this);
    m_http->fetch(
        detailUrl, QByteArray(), headers,
        [this, self, generation, index, detailUrl](QNetworkReply *reply) {
            if (self.isNull())
                return;
            if (m_done || generation != m_generation)
                return;
            if (reply == nullptr) {
                handleDetail(index, QString(), detailUrl, false, tr("详情页请求没有发出去"));
                return;
            }
            if (!HttpClient::isHttpSuccess(reply)) {
                const QString error = HttpClient::describeError(reply);
                reply->deleteLater();
                handleDetail(index, QString(), detailUrl, false, error);
                return;
            }
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
            const QUrl base = reply->url().isValid() ? reply->url() : detailUrl;
            reply->deleteLater();
            if (tooLarge) {
                handleDetail(index, QString(), base, false, tr("详情页响应过大"));
                return;
            }
            handleDetail(index, HtmlEncoding::decode(raw), base, true, QString());
        },
        NetLimits::kHtmlBytes, m_origin);
}

void MusicWebProvider::handleDetail(int index, const QString &html, const QUrl &base, bool ok,
                                    const QString &error)
{
    if (m_done)
        return;
    const Entry entry = m_entries.value(index);
    if (ok && !html.isEmpty()) {
        const QUrl media = PageMediaExtractor::extractMediaUrl(html, base);
        if (!media.isEmpty()) {
            Entry fixed = entry;
            // 列表页只有歌名没有歌手时，用详情页 <title> 补一次：
            // 详情标题通常是“歌名 - 歌手 - 站点”，比列表页更完整。
            if (fixed.artist.isEmpty()) {
                QString title;
                QString artist;
                splitTitleArtist(detailTitleText(html), &title, &artist);
                if (!artist.isEmpty()) {
                    fixed.title = title;
                    fixed.artist = artist;
                }
            }
            // 探测期只验第一条：能拿到音频地址不等于能播，403/签名过期的地址
            // 若被当成成功，用户保存后一搜就是全部播不了。
            if (m_verifyBudget > 0) {
                --m_verifyBudget;
                verifyMedia(index, fixed, media, base);
                return;
            }
            completeDetail(index, fixed, media, QString());
            return;
        }
        completeDetail(index, entry, QUrl(),
                       tr("详情页没有取到音频地址（页面可能由脚本动态生成）"));
        return;
    }
    completeDetail(index, entry, QUrl(),
                   error.isEmpty() ? tr("详情页打不开") : error);
}

/// @brief 探测期可播校验：Range 只取首字节，看状态码与 Content-Type。
void MusicWebProvider::verifyMedia(int index, const Entry &entry, const QUrl &media,
                                   const QUrl &referer)
{
    if (m_done)
        return;
    if (m_http == nullptr) {
        completeDetail(index, entry, QUrl(), tr("没有可用的网络客户端"));
        return;
    }
    QHash<QString, QString> headers;
    for (auto it = m_config.headers.constBegin(); it != m_config.headers.constEnd(); ++it)
        headers.insert(it.key(), it.value());
    headers.insert(QStringLiteral("Referer"), referer.toString());
    const quint64 generation = m_generation;
    QPointer<MusicWebProvider> self(this);
    m_http->fetch(
        media, QByteArrayLiteral("bytes=0-0"), headers,
        [this, self, generation, index, entry, media](QNetworkReply *reply) {
            if (self.isNull() || m_done || generation != m_generation) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            QString failure;
            if (reply == nullptr) {
                failure = tr("音频地址无法访问");
            } else {
                const int status =
                    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                const QString type =
                    reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
                // 服务端可能忽略 Range 直接推整首；接收上限会中止正文，
                // 判定只看状态码与类型，不看是不是被截断。
                if (status != 200 && status != 206)
                    failure = tr("音频地址返回 HTTP %1").arg(status);
                else if (type.contains(QLatin1String("html"))
                         || type.startsWith(QLatin1String("text/")))
                    failure = tr("音频地址返回的是网页（多为防盗链或需要登录）");
                reply->deleteLater();
            }
            completeDetail(index, entry, failure.isEmpty() ? media : QUrl(), failure);
        },
        kVerifyBytes, m_origin);
}

void MusicWebProvider::completeDetail(int index, const Entry &entry, const QUrl &media,
                                      const QString &failure)
{
    if (m_done)
        return;
    if (m_inFlight > 0)
        --m_inFlight;
    if (index >= 0 && index < m_slotState.size()) {
        if (!media.isEmpty() && index < m_slotItems.size()) {
            m_slotState[index] = 1;
            m_slotItems[index] = makeItem(entry, media);
        } else {
            m_slotState[index] = 2;
            if (m_firstFailure.isEmpty())
                m_firstFailure = failure.isEmpty() ? tr("详情页没有取到音频地址") : failure;
        }
    }
    flushSlots();
    pumpDetails();
}

/// @brief 只输出“已经连续完成”的那一段，保证结果顺序与搜索页一致。
void MusicWebProvider::flushSlots()
{
    const int scheduled = qMin(m_entries.size(), m_detailBudget);
    bool appended = false;
    while (m_flushCursor < scheduled && m_flushCursor < m_slotState.size()
           && m_slotState.at(m_flushCursor) != 0) {
        if (m_slotState.at(m_flushCursor) == 1 && m_flushCursor < m_slotItems.size()) {
            m_items.append(m_slotItems.at(m_flushCursor));
            appended = true;
        }
        ++m_flushCursor;
    }
    if (appended)
        emitProgress();
}

MediaItem MusicWebProvider::makeItem(const Entry &entry, const QUrl &media) const
{
    MediaItem item;
    item.type = MediaType::Music;
    item.title = entry.title;
    item.artist = entry.artist;
    item.url = media;
    item.webUrl = entry.detailUrl;
    item.sourceId = m_config.id;
    item.sourceOrigin = m_origin;
    // 播放时 Referer 也必须是详情页：只带站点根会被防盗链拒绝。
    item.headers.insert(QStringLiteral("Referer"), entry.detailUrl.toString());
    item.quality = inferQuality(entry.title + QLatin1Char(' ') + media.toString(),
                                MediaType::Music);
    return item;
}

void MusicWebProvider::emitProgress()
{
    if (m_items.isEmpty())
        return;
    emit itemsReady(m_config.id, m_items, 0);
}

void MusicWebProvider::finish(const QString &error)
{
    if (m_done)
        return;
    m_done = true;
    if (!m_items.isEmpty()) {
        MVP_LOG_INFO(lcMusicWeb) << "取到" << m_items.size() << "条音频地址";
        emit finished(m_config.id, m_items, 0, QString());
        return;
    }
    QString reason = error;
    if (reason.isEmpty())
        reason = m_firstFailure;
    if (reason.isEmpty())
        reason = tr("搜索命中但每一条都没取到音频地址");
    MVP_LOG_WARNING(lcMusicWeb) << "没有取到音频地址：" << reason;
    emit finished(m_config.id, {}, 0, reason);
}

void MusicWebProvider::abort()
{
    m_done = true;
    ++m_generation;
}

// ------------------------------------------------------------------ 纯解析

QVector<MusicWebProvider::Entry> MusicWebProvider::parseSearchPage(const QString &html,
                                                                   const QUrl &base,
                                                                   const QString &keyword,
                                                                   int limit)
{
    QVector<Entry> result;
    if (html.isEmpty() || !base.isValid())
        return result;

    const QString host = normalizedHost(base);
    static const QRegularExpression anchorRe(
        QStringLiteral("(?is)<a\\s[^>]*href\\s*=\\s*[\"']([^\"']+)[\"'][^>]*>"
                       "([\\s\\S]{0,240}?)</a>"));

    // 先收集所有“同域、非导航、非直链”的锚点，评分排序后才截断。
    struct Anchor
    {
        QUrl url;
        QString title;
    };
    QVector<Anchor> anchors;
    QSet<QString> seenUrls;
    QRegularExpressionMatchIterator it = anchorRe.globalMatch(html);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const QString href = match.captured(1).trimmed();
        if (href.isEmpty())
            continue;
        const QString lowerHref = href.toLower();
        if (lowerHref.startsWith(QLatin1String("javascript:"))
            || lowerHref.startsWith(QLatin1Char('#'))
            || lowerHref.startsWith(QLatin1String("mailto:"))
            || lowerHref.startsWith(QLatin1String("tel:"))) {
            continue;
        }
        const QUrl url = base.resolved(QUrl(href));
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (normalizedHost(url) != host)
            continue;
        // 直链本身就是音频，不是详情页；留给详情页解析去取，不当条目。
        if (MediaExtensions::isDirectLinkSuffix(MediaExtensions::suffixFromUrl(url)))
            continue;
        if (url == base)
            continue;
        const QString path = url.path();
        if (path.isEmpty() || path == QLatin1String("/") || isNavPath(path))
            continue;
        const QString title = cleanTitle(
            HtmlText::stripTags(match.captured(2), kTextPolicy));
        if (title.isEmpty() || title.size() > 80)
            continue;
        if (isNavText(title))
            continue;
        const QString key = url.toString();
        if (seenUrls.contains(key))
            continue;
        seenUrls.insert(key);
        anchors.append(Anchor{url, title});
    }

    // 评分：锚文本含关键词最可信，其次路径落在详情目录，再次带“歌名 - 歌手”分隔。
    struct Scored
    {
        Anchor anchor;
        int score = 0;
    };
    QVector<Scored> scored;
    scored.reserve(anchors.size());
    for (const Anchor &anchor : anchors) {
        int score = 0;
        if (!keyword.isEmpty() && anchor.title.contains(keyword, Qt::CaseInsensitive))
            score += 3;
        if (isDetailPath(anchor.url.path()))
            score += 2;
        const QString raw = HtmlText::stripTags(anchor.title, kTextPolicy);
        if (raw.contains(QLatin1String(" - ")) || raw.contains(QChar(0x2014))
            || raw.contains(QLatin1Char('_')) || raw.contains(QLatin1Char('|')))
            score += 1;
        scored.append(Scored{anchor, score});
    }

    // 一条都没命中“详情特征”时退回目录分组：同一目录下成批出现的链接
    // 通常是列表（/music/123.html），比零散链接更像条目。
    if (scored.isEmpty()) {
        return result;
    }
    bool anyDetail = false;
    for (const Scored &item : scored) {
        if (isDetailPath(item.anchor.url.path())) {
            anyDetail = true;
            break;
        }
    }
    if (!anyDetail) {
        QHash<QString, int> groupCount;
        for (const Scored &item : scored) {
            const QStringList segments = item.anchor.url.path().split(QLatin1Char('/'),
                                                                     Qt::SkipEmptyParts);
            const QString group = segments.isEmpty() ? QString() : segments.first().toLower();
            groupCount[group] += 1;
        }
        QString bestGroup;
        int bestCount = 0;
        for (auto iter = groupCount.cbegin(); iter != groupCount.cend(); ++iter) {
            if (iter.value() > bestCount) {
                bestCount = iter.value();
                bestGroup = iter.key();
            }
        }
        if (bestCount < 3)
            return result;
        QVector<Scored> kept;
        for (const Scored &item : scored) {
            const QStringList segments = item.anchor.url.path().split(QLatin1Char('/'),
                                                                     Qt::SkipEmptyParts);
            const QString group = segments.isEmpty() ? QString() : segments.first().toLower();
            if (group == bestGroup)
                kept.append(item);
        }
        scored = kept;
    }

    std::stable_sort(scored.begin(), scored.end(), [](const Scored &a, const Scored &b) {
        return a.score > b.score;
    });

    const int take = qMin(scored.size(), qMax(1, limit));
    for (int i = 0; i < take; ++i) {
        Entry entry;
        splitTitleArtist(scored.at(i).anchor.title, &entry.title, &entry.artist);
        entry.detailUrl = scored.at(i).anchor.url;
        if (entry.title.isEmpty())
            continue;
        result.append(entry);
    }
    return result;
}

void MusicWebProvider::splitTitleArtist(const QString &raw, QString *title, QString *artist)
{
    const QString text = cleanTitle(raw);
    if (title != nullptr)
        *title = text;
    if (artist != nullptr)
        artist->clear();
    if (text.isEmpty())
        return;

    static const QRegularExpression separator(
        QStringLiteral("(?:\\s+-\\s+|—|–|_|\\||｜|·)"));
    QStringList parts = text.split(separator, Qt::SkipEmptyParts);
    if (parts.size() < 2) {
        return;
    }
    // “歌名 - 歌手 - 站点名”：最后一段通常是站点名，去掉后再按前两段取值。
    if (parts.size() >= 3 && looksLikeSiteName(parts.last()))
        parts.removeLast();
    if (parts.size() < 2)
        return;
    if (title != nullptr)
        *title = parts.at(0).trimmed();
    if (artist != nullptr)
        *artist = parts.at(1).trimmed();
}

QString MusicWebProvider::detailTitleText(const QString &html)
{
    if (html.isEmpty())
        return QString();
    static const QRegularExpression titleRe(QStringLiteral("(?is)<title[^>]*>(.*?)</title>"));
    const QRegularExpressionMatch match = titleRe.match(html);
    if (!match.hasMatch())
        return QString();
    return HtmlText::stripTags(match.captured(1), kTextPolicy).simplified();
}
