/// @file MaccmsWebProvider.cpp
/// @brief 苹果 CMS 网页影视源：站点探测、多策略搜索、详情解析与并发取直链。
#include "net/MaccmsWebProvider.h"
#include "util/Logging.h"

#include "net/HttpClient.h"
#include "net/NetLimits.h"
#include "net/ProbeWords.h"
#include "net/SourceProbe.h"
#include "util/HeaderPolicy.h"
#include "util/HtmlEncoding.h"
#include "util/HtmlText.h"
#include "util/MediaExtensions.h"
#include "util/NetworkAddressPolicy.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>
#include <QUrlQuery>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcWeb, "mvp.net.webvideo")

namespace {

/// 把“站点自己的片段 + 全局片段”拼成一条 href 正则。
/// 片段已外置到 probe-rules.json 的 pagePatterns 段，站点再出新写法只改配置、
/// 不用重新编译；站点覆盖（sites 段）里的片段排在最前面，优先命中。
QString hrefPattern(const QStringList &sitePatterns, const QStringList &globalPatterns)
{
    QStringList parts = sitePatterns;
    parts.append(globalPatterns);
    // [^"]*? 允许片段前面还带着模板前缀（/index.php/vod/… 之类）。
    return QStringLiteral("[^\"]*?(?:%1)").arg(parts.join(QLatin1Char('|')));
}

QString decodeEntities(const QString &raw)
{
    // 采集站经常把同一段文字做两次 HTML 转义（&amp;#39; / &amp;quot;）。
    // 最多解两轮；数字实体也要还原，否则片名里会出现 &#x4E07; 这种原样文本。
    static const HtmlTextPolicy policy{2, true, true, true};
    return HtmlText::decodeEntities(raw, policy);
}

QString stripTags(const QString &raw)
{
    static const HtmlTextPolicy policy{2, true, true, true};
    return HtmlText::stripTags(raw, policy);
}

/// player_aaaa 里的地址是 JS 字符串：\u56fd 这种转义必须先还原成中文，
/// 否则百分号编码出来的路径是错的（实测解码前请求 404，解码后 200）
QString unescapeJsUrl(const QString &raw)
{
    QString text = raw;
    text.replace(QStringLiteral("\\/"), QStringLiteral("/"));
    text.replace(QStringLiteral("\\\""), QStringLiteral("\""));
    text.replace(QStringLiteral("\\u0026"), QStringLiteral("&"));

    QRegularExpression unicode(QStringLiteral("\\\\u([0-9a-fA-F]{4})"));
    QRegularExpressionMatchIterator it = unicode.globalMatch(text);
    QString result;
    int last = 0;
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        result += text.mid(last, match.capturedStart() - last);
        result += QChar(static_cast<ushort>(match.captured(1).toUInt(nullptr, 16)));
        last = match.capturedEnd();
    }
    result += text.mid(last);
    return result;
}

/// 交给 QUrl 做百分号编码，中文路径必须编码后才能被 CDN 认出来
/// @param trustedOrigin 当前网页源的 scheme+host；用于拒绝公网页面返回的
///        本机/内网媒体地址，避免客户端被当成 SSRF 跳板。
QUrl encodeMediaUrl(const QString &decoded, const QUrl &trustedOrigin)
{
    QUrl url(decoded);
    if (!url.isValid())
        return QUrl();
    if (url.host().isEmpty())
        return QUrl();
    // 远程 HTML 里的播放参数可以伪造 file:///UNC/smb://；这里只接受 http(s)，
    // 防止后续代理/回退逻辑把本地文件路径当媒体地址。
    if (!NetworkAddressPolicy::isHttpMediaUrl(url))
        return QUrl();
    if (!NetworkAddressPolicy::allowsMediaTarget(url, trustedOrigin))
        return QUrl();
    return QUrl(url.toString(QUrl::FullyEncoded));
}

bool looksLikeStream(const QString &url)
{
    const QUrl parsed(url);
    if (!parsed.isValid() || parsed.host().isEmpty())
        return false;
    // 只认 path 末尾（以及 query 里嵌套的播放地址）的扩展名；
    // `https://mp4.example.com/play` 这种主机名含 mp4 的地址不是直链。
    const auto pathLooksLikeStream = [](QString path) {
        // CDN 偶尔给出 `/a.mp4/` 形式，尾斜杠不应影响扩展名判断。
        while (path.endsWith(QLatin1Char('/')))
            path.chop(1);
        const QString suffix = MediaExtensions::suffixFromPath(path);
        // 影视源实际会返回 .ts/.mov/.webm 等直链；只认 mp4/flv/mkv 会把
        // 这些有效线路提前判死。m3u8 单独保留，下载后缀表不含播放列表。
        return suffix == QStringLiteral("m3u8")
            || MediaExtensions::isDownloadVideoSuffix(suffix);
    };
    if (pathLooksLikeStream(parsed.path()))
        return true;
    const QUrlQuery query(parsed);
    for (const auto &item : query.queryItems(QUrl::FullyDecoded)) {
        // query 里的嵌套地址本身可能还带 query（?url=https://.../a.mp4?token=...），
        // 直接匹配整串会漏；应按嵌套 URL 的 path 判断。
        const QUrl nested(item.second);
        if (nested.isValid() && pathLooksLikeStream(nested.path()))
            return true;
    }
    return false;
}

/// 无后缀直链的探测结果是否可信。
/// @note 只信明确的音视频 MIME；octet-stream 太泛（很多下载接口都这么回），
///       必须同时看到足够大的总长度才当媒体，避免把几十字节的占位页当视频。
bool looksLikeMediaResponse(QNetworkReply *reply)
{
    if (reply == nullptr || !HttpClient::isHttpSuccess(reply))
        return false;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status != 200 && status != 206)
        return false;

    const QString type = reply->header(QNetworkRequest::ContentTypeHeader)
                             .toString()
                             .section(QLatin1Char(';'), 0, 0)
                             .trimmed()
                             .toLower();
    if (type.startsWith(QStringLiteral("video/"))
        || type.startsWith(QStringLiteral("audio/"))) {
        return true;
    }
    if (type == QStringLiteral("application/vnd.apple.mpegurl")
        || type == QStringLiteral("application/x-mpegurl")
        || type == QStringLiteral("audio/mpegurl")) {
        return true;
    }
    if (type != QStringLiteral("application/octet-stream"))
        return false;

    bool ok = false;
    qint64 total = -1;
    const QByteArray contentRange = reply->rawHeader("Content-Range").toLower();
    const int slash = contentRange.lastIndexOf('/');
    if (slash >= 0)
        total = contentRange.mid(slash + 1).toLongLong(&ok);
    if (!ok) {
        total = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong(&ok);
    }
    return ok && total >= 1024 * 1024;
}

/// 站点把播放地址写成自己的域名占位（encrypt 3 的典型形态），这种拿不到直链
bool isHostPlaceholder(const QString &url)
{
    const QUrl parsed(url);
    if (parsed.host().isEmpty())
        return true;
    const QString path = parsed.path();
    if (!path.isEmpty() && path != QLatin1String("/"))
        return false;
    // 根路径不一定都是占位：有的站点把真实地址塞在 query 里，例如
    // `https://host/?url=https://cdn.example.com/a.mp4`。只要 query 里
    // 还能拆出带主机的绝对地址，就交给后面的直链判断，不能在这里提前判死。
    const QUrlQuery query(parsed);
    for (const auto &item : query.queryItems(QUrl::FullyDecoded)) {
        const QUrl nested(item.second);
        if (nested.isValid() && !nested.host().isEmpty())
            return false;
    }
    return true;
}

/// 线路号提取：片段同样外置（pagePatterns.videoSid），每个片段带一个捕获组。
/// 顺序即优先级：先认标准路由和两段式，再认模板自定写法。
/// 站点覆盖里的播放片段如果自带捕获组也要先试，所以由调用方把覆盖表拼在前面。
QString pickSid(const QString &href, const QStringList &sitePatterns)
{
    QStringList patterns = sitePatterns;
    patterns.append(ProbeWords::videoSidPatterns());
    for (const QString &fragment : patterns) {
        // 覆盖表里的片段可能没有捕获组（纯路径），正则能编译但 captured(1) 为空，
        // 这种情况直接跳过，不要把它当成“sid 是空串”。
        if (!fragment.contains(QLatin1Char('(')))
            continue;
        const QRegularExpression re(fragment);
        if (!re.isValid() || re.captureCount() < 1)
            continue;
        const QRegularExpressionMatch match = re.match(href);
        if (match.hasMatch())
            return match.captured(1);
    }
    return QString();
}

/// 只取 href，不抓锚文本：这批站点的列表项和剧集按钮里都是嵌套 div，
/// 锚文本往往不是纯文本，标题统一从详情页取
QVector<QString> extractHrefs(const QString &html, const QString &pattern)
{
    QVector<QString> hrefs;
    // 站点模板有双引号也有单引号，只认 href="..." 会漏掉整页结果。
    const QString expression =
        QStringLiteral("<a[^>]*href\\s*=\\s*[\"'](%1)[\"']").arg(pattern);
    const QRegularExpression re(expression);
    QRegularExpressionMatchIterator it = re.globalMatch(html);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const QString href = match.captured(1).trimmed();
        if (!href.isEmpty())
            hrefs.append(href);
    }
    return hrefs;
}

/// 连 href 带锚文本一起取（保持页面顺序）：有的模板把片名放在内层 <span>，
/// 整段取出来再去标签。按钮文字（详情/播放/下载）要滤掉，
/// 否则热门推荐位会被误当成搜索结果。
QVector<QPair<QString, QString>> extractEntries(const QString &html, const QString &pattern)
{
    QVector<QPair<QString, QString>> entries;
    const QString expression =
        QStringLiteral("<a[^>]*href\\s*=\\s*[\"'](%1)[\"'][^>]*>([\\s\\S]{0,200}?)</a>")
            .arg(pattern);
    const QRegularExpression re(expression);
    QRegularExpressionMatchIterator it = re.globalMatch(html);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        const QString href = match.captured(1).trimmed();
        if (href.isEmpty())
            continue;
        const QString title = stripTags(match.captured(2));
        if (title.isEmpty() || title.size() > 40)
            continue;
        if (title.contains(QStringLiteral("详情")) || title.contains(QStringLiteral("播放"))
            || title.contains(QStringLiteral("下载")) || title.contains(QStringLiteral("查看"))) {
            continue;
        }
        entries.append(qMakePair(href, title));
    }
    return entries;
}

QString firstGroup(const QString &html, const QString &pattern)
{
    const QRegularExpression re(pattern);
    const QRegularExpressionMatch match = re.match(html);
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

QString metaContent(const QString &html, const QString &key)
{
    const QRegularExpression tagRe(
        QStringLiteral("<meta[^>]*%1[^>]*>").arg(key), QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch tagMatch = tagRe.match(html);
    if (!tagMatch.hasMatch())
        return QString();
    const QString tag = tagMatch.captured(0);
    const QRegularExpression contentRe(QStringLiteral("content=\"([^\"]*)\""));
    const QRegularExpressionMatch contentMatch = contentRe.match(tag);
    return contentMatch.hasMatch() ? contentMatch.captured(1).trimmed() : QString();
}

/// 详情页标题。部分模板的 <h1> 里还套着 <a>/<span>（如 <h1><a>十万狂花入梦来</a></h1>），
/// 用“纯文本”正则抓不到，所以整段取出来再去标签；再不行退回 og:title / <title>，
/// 并按采集站常见写法清掉《》、站点后缀和“在线观看”这类装饰词。
QString detailTitle(const QString &html)
{
    const QString h1 = stripTags(firstGroup(html, QStringLiteral("<h1[^>]*>([\\s\\S]{0,200}?)</h1>")));
    if (!h1.isEmpty())
        return h1;

    QString candidate = stripTags(metaContent(html, QStringLiteral("property=\"og:title\"")));
    if (candidate.isEmpty())
        candidate = stripTags(
            firstGroup(html, QStringLiteral("<title[^>]*>([\\s\\S]{0,200}?)</title>")));
    if (candidate.isEmpty())
        return QString();

    const QRegularExpression bracket(QStringLiteral("《([^》]{1,60})》"));
    const QRegularExpressionMatch match = bracket.match(candidate);
    if (match.hasMatch())
        return match.captured(1).simplified();

    int cut = candidate.indexOf(QStringLiteral(" - "));
    if (cut <= 0)
        cut = candidate.indexOf(QLatin1Char('_'));
    if (cut > 0)
        candidate.truncate(cut);
    // 只剥掉结尾的“在线观看/高清/电影/电视剧”等装饰词。
    // 不能在任意位置 remove：像《电影人生》这种片名会被删成《人生》。
    static const QStringList suffixes = {
        QStringLiteral("在线观看"), QStringLiteral("完整版"), QStringLiteral("高清"),
        QStringLiteral("电影"), QStringLiteral("电视剧"), QStringLiteral("百度云")};
    const QString before = candidate;
    bool stripped = false;
    do {
        stripped = false;
        for (const QString &word : suffixes) {
            if (candidate.endsWith(word)) {
                candidate.chop(word.size());
                candidate = candidate.trimmed();
                stripped = true;
            }
        }
    } while (stripped);
    if (candidate.isEmpty())
        candidate = before;
    return candidate.simplified();
}

} // namespace

MaccmsWebProvider::MaccmsWebProvider(const SourceConfig &config, HttpClient *http,
                                     QObject *parent)
    : SearchProviderBase(parent)
    , m_config(config)
    // 网页源的请求链最长（首页→建议→搜索→详情→播放），超时/取消时必须能
    // 单独中止，不能调用共享 HttpClient 的 abortAll() 误伤其它搜索源。
    , m_http(new HttpClient(this))
{
    Q_UNUSED(http)
}

/// @brief 中止本轮搜索及全部在途请求。
void MaccmsWebProvider::abort()
{
    // 先置 done，abort 同步触发的 finished 回调不会再启动下一跳请求。
    m_done = true;
    if (m_http != nullptr)
        m_http->abortAll();
}

/// @brief 发起搜索：先探测站点入口，再按联想词/搜索页多策略尝试。
/// @param keyword 用户关键词。
/// @param limit 返回条数上限。
void MaccmsWebProvider::search(const QString &keyword, int limit)
{
    // 同一个 provider 可能被“测试”按钮复用；上一轮还没结束时再次搜索，
    // 必须先作废旧代次并收掉在途请求，否则旧页面的回调会把候选/条目混进新一轮结果。
    ++m_runGeneration;
    abort();
    m_keyword = keyword.trimmed();
    // 搜索页只拿候选，详情/播放页按 4 路并发抓取；上限跟设置一致，
    // 但保留 50 条的硬上限，避免一次搜索打出几百个请求。
    m_limit = qBound(1, limit, 50);
    m_keywordEncoded = QString::fromLatin1(QUrl::toPercentEncoding(m_keyword));
    m_done = false;
    m_candidates.clear();
    m_slots.clear();
    m_items.clear();
    m_searchErrors.clear();
    m_firstFailure.clear();
    m_filtered = 0;
    m_nextCursor = 0;
    m_active = 0;
    m_rootLength = 0;
    // 同一个 provider 可能被“测试”按钮复用多次；上一轮用过的降级分支
    // 必须清零，否则新一轮会跳过 suggest/HTML 搜索，误判成“没有结果”。
    m_suggestUsed = false;
    m_htmlSearchTried = false;
    m_listingMode = false;
    m_randomListing = false;
    m_latestUrls.clear();
    m_latestCursor = 0;

    if (!prepareRoot())
        return;

    if (m_http == nullptr) {
        finish(tr("网络模块未就绪"));
        return;
    }
    fetchRoot();
}

/// @brief 把配置里的站点地址归一成根地址；失败时直接 finish。
bool MaccmsWebProvider::prepareRoot()
{
    QString base = m_config.urlTemplate.trimmed();
    if (base.isEmpty()) {
        finish(tr("没有配置站点地址"));
        return false;
    }
    // 站点根只保留 scheme/host/port/path；直接字符串补 `/` 会把
    // `https://host/api.php?x=1` 变成 `...?x=1/`，后续拼路径全部失效。
    QUrl rootUrl(base);
    if (!NetworkAddressPolicy::isHttpMediaUrl(rootUrl)) {
        finish(tr("站点地址不是 http/https：%1").arg(base));
        return false;
    }
    if (rootUrl.path().isEmpty())
        rootUrl.setPath(QStringLiteral("/"));
    else if (!rootUrl.path().endsWith(QLatin1Char('/')))
        rootUrl.setPath(rootUrl.path() + QLatin1Char('/'));
    rootUrl.setQuery(QString());
    rootUrl.setFragment(QString());
    m_root = rootUrl.toString(QUrl::FullyEncoded);
    return true;
}

/// @brief 最新/随机模式共用的清场与站点根准备。
bool MaccmsWebProvider::prepareListingState(int limit)
{
    ++m_runGeneration;
    abort();
    m_done = false;
    m_keyword.clear();
    m_keywordEncoded.clear();
    m_limit = qBound(1, limit, 50);
    m_candidates.clear();
    m_slots.clear();
    m_items.clear();
    m_searchErrors.clear();
    m_firstFailure.clear();
    m_filtered = 0;
    m_nextCursor = 0;
    m_active = 0;
    m_rootLength = 0;
    m_suggestUsed = false;
    m_htmlSearchTried = false;
    m_listingMode = true;
    m_latestUrls.clear();
    m_latestCursor = 0;
    if (!prepareRoot())
        return false;
    if (m_http == nullptr) {
        finish(tr("网络模块未就绪"));
        return false;
    }
    return true;
}

/// @brief 最新影视：抓配置的最新页；未配置时按常见分类页路径逐级降级。
void MaccmsWebProvider::searchLatest(int limit)
{
    if (!prepareListingState(limit))
        return;
    m_randomListing = false;
    if (!m_config.latestUrlTemplate.trimmed().isEmpty()) {
        m_latestUrls.append(m_config.latestUrlTemplate.trimmed());
    } else {
        m_latestUrls.append(QStringLiteral("/vodtype/1.html"));
        m_latestUrls.append(QStringLiteral("/vodshow/1-----------.html"));
        m_latestUrls.append(QStringLiteral("/vodshow/20-----------.html"));
        m_latestUrls.append(QStringLiteral("/"));
    }
    fetchNextLatest();
}

/// @brief 随机影视：抓首页/推荐页后随机抽，结果只叫“随机推荐”。
void MaccmsWebProvider::searchRandom(int limit)
{
    if (!prepareListingState(limit))
        return;
    m_randomListing = true;
    m_latestUrls.append(m_config.randomUrlTemplate.trimmed().isEmpty()
                            ? QStringLiteral("/")
                            : m_config.randomUrlTemplate.trimmed());
    fetchNextLatest();
}

/// @brief 依次尝试最新入口；全部失败才报“没有找到最新内容”。
void MaccmsWebProvider::fetchNextLatest()
{
    if (m_done)
        return;
    if (m_latestCursor >= m_latestUrls.size()) {
        finish(m_randomListing ? tr("没有找到随机推荐影视") : tr("没有找到最新影视"));
        return;
    }
    const QUrl url = siteUrl(m_latestUrls.at(m_latestCursor++));
    const quint64 generation = m_runGeneration;
    QPointer<MaccmsWebProvider> self(this);
    requestHtml(url, [self, generation](bool ok, const QString &html) {
        if (self.isNull() || self->m_runGeneration != generation || self->m_done)
            return;
        if (!ok || html.size() < 500) {
            self->fetchNextLatest();
            return;
        }
        self->afterListing(html, self->m_randomListing);
    });
}

/// @brief 返回请求站点页面时复用的请求头。
QHash<QString, QString> MaccmsWebProvider::requestHeaders() const
{
    QHash<QString, QString> headers = m_config.headers;
    // 站点根地址在“一键更新”后可能变了，旧 Referer 不能继续沿用
    headers.insert(QStringLiteral("Referer"), m_root);
    if (!m_config.cookie.isEmpty())
        headers.insert(QStringLiteral("Cookie"), m_config.cookie);
    if (!headers.contains(QStringLiteral("Accept")))
        headers.insert(QStringLiteral("Accept"),
                       QStringLiteral("text/html,application/xhtml+xml,*/*;q=0.8"));
    return headers;
}

/// @brief 返回请求媒体直链时复用的请求头（含 Referer/Cookie）。
QHash<QString, QString> MaccmsWebProvider::mediaHeaders() const
{
    // 播放/下载与站点请求共用同一份 Referer/Cookie 规则，避免两套实现漂移。
    return requestHeaders();
}

/// @brief 把站点相对路径补成绝对地址。
QUrl MaccmsWebProvider::siteUrl(const QString &relative) const
{
    if (relative.isEmpty())
        return QUrl();
    const QUrl parsed(relative);
    if (NetworkAddressPolicy::isHttpMediaUrl(parsed))
        return parsed;
    QString path = relative;
    if (path.startsWith(QLatin1Char('/')))
        path.remove(0, 1);
    return QUrl(m_root + path);
}

/// @brief 返回站点请求的可信源站。
/// @note 这里必须是配置的站点根，不能用详情页/播放页地址反推；否则远程页面
///       返回的本机地址会把自己当成可信源站。
QUrl MaccmsWebProvider::sourceOrigin() const
{
    return HeaderPolicy::originOnly(QUrl(m_root));
}

/// @brief 请求一页 HTML，限长后交给回调。
void MaccmsWebProvider::requestHtml(
    const QUrl &url, const std::function<void(bool, const QString &)> &callback)
{
    if (url.isEmpty()) {
        callback(false, QString());
        return;
    }
    const quint64 generation = m_runGeneration;
    QPointer<MaccmsWebProvider> self(this);
    m_http->fetch(url, QByteArray(), requestHeaders(),
                  [self, generation, callback](QNetworkReply *reply) {
                      if (self.isNull()) {
                          // 源已被超时/取消销毁，迟到的响应必须自己收尾，
                          // 否则 reply 会一直挂在共享的 HttpClient 上。
                          if (reply != nullptr) {
                              reply->abort();
                              reply->deleteLater();
                          }
                          return;
                      }
                      if (self->m_runGeneration != generation) {
                          // 上一轮已被 abort，迟到的响应不能再驱动新一轮请求链。
                          if (reply != nullptr)
                              reply->deleteLater();
                          return;
                      }
                      if (reply == nullptr) {
                          callback(false, QString());
                          return;
                      }
                      // 先判 HTTP 状态再读正文：404/500 的大错误页不应先被
                      // 读进内存，也不该让“超过上限”覆盖真实状态码。
                      if (!HttpClient::isHttpSuccess(reply)) {
                          MVP_LOG_DEBUG(lcWeb) << "请求失败"
                                       << HttpClient::redactUrl(reply->url())
                                       << HttpClient::describeError(reply);
                          reply->deleteLater();
                          callback(false, QString());
                          return;
                      }
                      bool tooLarge = false;
                      const QByteArray raw =
                          HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
                      if (tooLarge) {
                          MVP_LOG_WARNING(lcWeb) << "页面超过" << NetLimits::kHtmlBytes
                                           << "字节上限："
                                           << HttpClient::redactUrl(reply->url());
                          reply->deleteLater();
                          callback(false, QString());
                          return;
                      }
                      if (raw.isEmpty()) {
                          MVP_LOG_DEBUG(lcWeb) << "页面为空："
                                       << HttpClient::redactUrl(reply->url());
                          reply->deleteLater();
                          callback(false, QString());
                          return;
                      }
                      reply->deleteLater();
                      callback(true, HtmlEncoding::decode(raw));
                  }, NetLimits::kHtmlBytes, sourceOrigin());
}

/// @brief 拉取站点首页，确认站点存活并记录基础地址。
void MaccmsWebProvider::fetchRoot()
{
    // 首页既能测"回首页"的长度基线，也是唯一的搜索入口来源：
    // 语料里 47/48 个可用站的搜索页都挂在某个具体模板路径上，
    // 盲试 6 条内置路径命中率低，先看首页自己的表单和链接再试。
    const quint64 generation = m_runGeneration;
    QPointer<MaccmsWebProvider> self(this);
    m_http->fetch(QUrl(m_root), QByteArray(), requestHeaders(),
                  [self, generation](QNetworkReply *reply) {
                      if (self.isNull()) {
                          if (reply != nullptr) {
                              reply->abort();
                              reply->deleteLater();
                          }
                          return;
                      }
                      if (self->m_runGeneration != generation) {
                          if (reply != nullptr)
                              reply->deleteLater();
                          return;
                      }
                      QString homeHtml;
                      if (reply != nullptr) {
                          if (HttpClient::isHttpSuccess(reply)) {
                              bool tooLarge = false;
                              const QByteArray raw = HttpClient::readAllLimited(
                                  reply, NetLimits::kHtmlBytes, &tooLarge);
                              if (!tooLarge && !raw.isEmpty()) {
                                  homeHtml = HtmlEncoding::decode(raw);
                                  self->m_rootLength = homeHtml.size();
                              }
                          }
                          reply->deleteLater();
                      }
                      self->prepareSearchEntry(homeHtml);
                      self->trySuggest();
                  }, NetLimits::kHtmlBytes, sourceOrigin());
}

/// @brief 从首页收集搜索入口与站点覆盖片段。
/// 顺序即优先级：sites 覆盖（人工实测过）> 首页表单/脚本发现 > videoSearchGuesses。
void MaccmsWebProvider::prepareSearchEntry(const QString &homeHtml)
{
    if (m_done)
        return;

    ProbeWords::SiteRule rule;
    const QUrl root(m_root);
    const bool hasRule = ProbeWords::siteRuleFor(root.host(), &rule);
    if (hasRule) {
        m_siteDetailPatterns = rule.detailPatterns;
        m_sitePlayPatterns = rule.playPatterns;
    }

    auto addTemplate = [this](const QString &templ) {
        const QString trimmed = templ.trimmed();
        // 没有 {keyword} 的模板不能当搜索入口（会一直返回首页）。
        if (trimmed.isEmpty() || !trimmed.contains(QLatin1String("{keyword}")))
            return;
        if (m_searchTemplates.contains(trimmed))
            return;
        m_searchTemplates.append(trimmed);
        // 路径形态：去掉 host，并把 {keyword} 挖掉，只剩“路径?参数=”，
        // 这样能和内置策略的固定字符串直接比较去重。
        QString path = trimmed;
        if (path.startsWith(QLatin1String("http"), Qt::CaseInsensitive)) {
            const QUrl url(path);
            path = url.path();
            if (!url.query().isEmpty())
                path += QLatin1Char('?') + url.query();
        }
        path.remove(QLatin1String("{keyword}"));
        m_templatePaths.append(path);
    };

    if (hasRule && !rule.searchTemplate.isEmpty())
        addTemplate(rule.searchTemplate);

    if (!homeHtml.isEmpty()) {
        const QStringList discovered =
            SourceProbe::discoverSearchTemplates(homeHtml, root, false);
        for (const QString &templ : discovered)
            addTemplate(templ);
        // 只有首页带影视特征时才追加语料猜测，普通站/下载壳不浪费请求。
        if (SourceProbe::hasVideoSiteSignals(homeHtml, root)) {
            for (const QString &templ : ProbeWords::videoSearchGuesses())
                addTemplate(templ);
        }
    }

    if (!m_searchTemplates.isEmpty()) {
        MVP_LOG_INFO(lcWeb) << "搜索入口" << m_searchTemplates.size() << "条"
                            << m_searchTemplates.first() << m_root;
    }
}

/// @brief 尝试站点联想接口，拿到更准确的标题后再搜索。
void MaccmsWebProvider::trySuggest()
{
    if (m_done)
        return;
    // 苹果CMS 的搜索建议接口：一次请求就能拿到 id/片名/海报，比解析搜索页少一跳，
    // 也不受"搜索页被换成热榜"这类改版影响。没有这个接口的站会返回 404/HTML，退回 HTML 搜索链。
    const QUrl url =
        siteUrl(QStringLiteral("index.php/ajax/suggest?mid=1&wd=") + m_keywordEncoded);
    const quint64 generation = m_runGeneration;
    QPointer<MaccmsWebProvider> self(this);
    m_http->fetch(url, QByteArray(), requestHeaders(),
                  [self, generation](QNetworkReply *reply) {
                      if (self.isNull()) {
                          if (reply != nullptr) {
                              reply->abort();
                              reply->deleteLater();
                          }
                          return;
                      }
                      if (self->m_runGeneration != generation) {
                          if (reply != nullptr)
                              reply->deleteLater();
                          return;
                      }
                      QByteArray raw;
                      bool ok = false;
                      if (reply != nullptr) {
                          if (HttpClient::isHttpSuccess(reply)) {
                              bool tooLarge = false;
                              raw = HttpClient::readAllLimited(reply, NetLimits::kJsonBytes,
                                                               &tooLarge);
                              ok = !tooLarge;
                          }
                          reply->deleteLater();
                      }
                      QJsonParseError parseError{};
                      const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
                      const QJsonArray list =
                          (ok && parseError.error == QJsonParseError::NoError
                           && document.isObject())
                              ? document.object().value(QStringLiteral("list")).toArray()
                              : QJsonArray();
                      if (list.isEmpty()) {
                          self->trySearch(0);
                          return;
                      }

                      for (const QJsonValue &value : list) {
                          if (self->m_candidates.size() >= self->m_limit)
                              break;
                          const QJsonObject item = value.toObject();
                          const QString id =
                              item.value(QStringLiteral("id")).toVariant().toString().trimmed();
                          if (id.isEmpty())
                              continue;
                          Candidate candidate;
                          // 苹果CMS 默认详情路径；路径不同的站会在下面整体退回 HTML 搜索
                          candidate.detailUrl =
                              self->siteUrl(QStringLiteral("voddetail/%1.html").arg(id));
                          candidate.title =
                              stripTags(item.value(QStringLiteral("name")).toString());
                          const QString pic =
                              decodeEntities(item.value(QStringLiteral("pic")).toString().trimmed());
                          if (!pic.isEmpty())
                              candidate.poster = self->siteUrl(pic).toString();
                          const QString remarks =
                              item.value(QStringLiteral("remarks")).toString()
                              + QLatin1Char(' ')
                              + item.value(QStringLiteral("vod_remarks")).toString();
                          candidate.quality = normalizedQuality(remarks, MediaType::Video);
                          if (candidate.quality.isEmpty())
                              candidate.quality = inferQuality(candidate.title, MediaType::Video);
                          self->m_candidates.append(candidate);
                      }
                      if (self->m_candidates.isEmpty()) {
                          self->trySearch(0);
                          return;
                      }
                      self->m_suggestUsed = true;
                      MVP_LOG_INFO(lcWeb) << "suggest 命中" << self->m_candidates.size() << "条"
                                 << self->m_root;
                      if (self->m_validationMode) {
                          self->finishCandidateValidation();
                          return;
                      }
                      self->m_nextCursor = 0;
                      self->m_active = 0;
                      self->startWorkers();
                  }, NetLimits::kJsonBytes, sourceOrigin());
}

/// @brief 模板里的 {keyword} 换成已编码关键词。
QUrl MaccmsWebProvider::renderSearchTemplate(const QString &templ) const
{
    QString filled = templ;
    filled.replace(QLatin1String("{keyword}"), m_keywordEncoded);
    return siteUrl(filled);
}

/// @brief 详情页 href 正则：站点覆盖片段在前，pagePatterns 全局表在后。
QString MaccmsWebProvider::detailPattern() const
{
    return hrefPattern(m_siteDetailPatterns, ProbeWords::videoDetailPatterns());
}

/// @brief 播放页 href 正则：站点覆盖片段在前，pagePatterns 全局表在后。
QString MaccmsWebProvider::playPattern() const
{
    return hrefPattern(m_sitePlayPatterns, ProbeWords::videoPlayPatterns());
}

/// @brief 按指定策略请求搜索页。
/// @param strategy 策略序号，失败后递增换下一种入口。
/// 序号空间前段是首页发现的搜索模板（0..templateCount-1），后段才是内置 6 种，
/// 这样语料里真实存在的入口先被试，内置策略只做兜底。
void MaccmsWebProvider::trySearch(int strategy)
{
    if (m_done)
        return;
    QPointer<MaccmsWebProvider> self(this);
    const quint64 generation = m_runGeneration;
    const int templateCount = m_searchTemplates.size();

    auto fail = [self, strategy, generation](const QString &reason) {
        if (self.isNull() || self->m_runGeneration != generation)
            return;
        self->m_searchErrors.append(QStringLiteral("策略%1：%2").arg(strategy + 1).arg(reason));
        self->trySearch(strategy + 1);
    };

    if (strategy == 0)
        m_htmlSearchTried = true;

    if (strategy < templateCount) {
        const QString templ = m_searchTemplates.at(strategy);
        requestHtml(renderSearchTemplate(templ),
                    [self, fail, strategy](bool ok, const QString &html) {
                        if (self.isNull())
                            return;
                        if (!ok) {
                            fail(tr("请求失败"));
                            return;
                        }
                        self->afterSearch(html, strategy);
                    });
        return;
    }

    const int builtin = strategy - templateCount;
    if (builtin > 5) {
        nextStrategyOrFinish();
        return;
    }

    // 内置策略和已发现的模板可能指向同一个地址（例如首页表单就是
    // /index.php/vod/search.html），已经试过就不再重复请求。
    // m_templatePaths 里的 {keyword} 已挖掉，可以直接和固定后缀比较。
    auto alreadyTried = [this](const QString &pathWithQuery) {
        return m_templatePaths.contains(pathWithQuery);
    };
    auto tryGet = [self, fail, strategy](const QString &pathWithQuery) {
        self->requestHtml(self->siteUrl(pathWithQuery + self->m_keywordEncoded),
                          [self, fail, strategy](bool ok, const QString &html) {
                              if (self.isNull())
                                  return;
                              if (!ok) {
                                  fail(tr("请求失败"));
                                  return;
                              }
                              self->afterSearch(html, strategy);
                          });
    };

    switch (builtin) {
    case 0: // 苹果CMS v10 标准搜索
        if (alreadyTried(QStringLiteral("/vodsearch/-------------.html?wd=")))
            trySearch(strategy + 1);
        else
            tryGet(QStringLiteral("/vodsearch/-------------.html?wd="));
        break;
    case 1: // 自定义模板（/video/ 系）
        if (alreadyTried(QStringLiteral("/search.html?wd=")))
            trySearch(strategy + 1);
        else
            tryGet(QStringLiteral("search.html?wd="));
        break;
    case 2: // 另一种路径形态
        if (alreadyTried(QStringLiteral("/search/-------------.html?wd=")))
            trySearch(strategy + 1);
        else
            tryGet(QStringLiteral("search/-------------.html?wd="));
        break;
    case 3: { // 苹果CMS v8 表单搜索
        QNetworkReply *reply =
            m_http->postForm(siteUrl(QStringLiteral("index.php?m=vod-search")),
                             QByteArray("wd=") + m_keywordEncoded.toUtf8(), requestHeaders(),
                             NetLimits::kHtmlBytes, sourceOrigin());
        if (reply == nullptr) {
            fail(tr("请求未发出"));
            break;
        }
        connect(reply, &QNetworkReply::finished, this, [self, reply, fail, generation, strategy] {
            reply->deleteLater();
            if (self.isNull() || self->m_runGeneration != generation)
                return;
            if (!HttpClient::isHttpSuccess(reply)) {
                fail(HttpClient::describeError(reply));
                return;
            }
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
            if (tooLarge) {
                fail(tr("搜索结果超过 4 MB 上限"));
                return;
            }
            if (raw.isEmpty()) {
                fail(tr("请求失败"));
                return;
            }
            self->afterSearch(HtmlEncoding::decode(raw), strategy);
        });
        break;
    }
    case 4: { // 帝国CMS 通用搜索
        QNetworkReply *reply = m_http->postForm(
            siteUrl(QStringLiteral("e/search/index.php")),
            QByteArray("show=title&tempid=1&keyboard=") + m_keywordEncoded.toUtf8(),
            requestHeaders(), NetLimits::kHtmlBytes, sourceOrigin());
        if (reply == nullptr) {
            fail(tr("请求未发出"));
            break;
        }
        connect(reply, &QNetworkReply::finished, this, [self, reply, fail, generation, strategy] {
            reply->deleteLater();
            if (self.isNull() || self->m_runGeneration != generation)
                return;
            if (!HttpClient::isHttpSuccess(reply)) {
                fail(HttpClient::describeError(reply));
                return;
            }
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
            if (tooLarge) {
                fail(tr("搜索结果超过 4 MB 上限"));
                return;
            }
            if (raw.isEmpty()) {
                fail(tr("请求失败"));
                return;
            }
            self->afterSearch(HtmlEncoding::decode(raw), strategy);
        });
        break;
    }
    case 5: { // 苹果CMS v10 显式路由：/index.php/vod/search.html
        // 语料实测：不少模板只保留了 index.php 这条搜索入口，
        // /vodsearch/-------------.html 与 /search.html 都直接 404。
        if (alreadyTried(QStringLiteral("/index.php/vod/search.html?wd="))) {
            trySearch(strategy + 1);
            break;
        }
        requestHtml(siteUrl(QStringLiteral("index.php/vod/search.html?wd=") + m_keywordEncoded),
                    [self, fail, strategy](bool ok, const QString &html) {
                        if (self.isNull())
                            return;
                        if (!ok) {
                            fail(tr("请求失败"));
                            return;
                        }
                        self->afterSearch(html, strategy);
                    });
        break;
    }
    }
}

/// @brief 解析搜索页：提取候选条目并进入详情/直链校验。
void MaccmsWebProvider::afterSearch(const QString &html, int strategy)
{
    if (m_done)
        return;
    if (html.size() < 500) {
        m_searchErrors.append(tr("策略%1 返回内容过短").arg(strategy + 1));
        trySearch(strategy + 1);
        return;
    }
    // 假阳性主力来源：搜索地址无效时站点直接回首页（长度几乎与首页一致，且不回显关键词）
    if (m_rootLength > 2000
        && qAbs(html.size() - m_rootLength) <= qMax(200, m_rootLength / 50)
        && !html.contains(m_keyword)) {
        m_searchErrors.append(tr("策略%1 返回的是首页内容（搜索入口被禁用或地址不对）")
                                  .arg(strategy + 1));
        trySearch(strategy + 1);
        return;
    }

    const QVector<QString> detailHrefs = extractHrefs(html, detailPattern());
    if (detailHrefs.isEmpty()) {
        m_searchErrors.append(tr("策略%1 没有解析到影片详情链接").arg(strategy + 1));
        trySearch(strategy + 1);
        return;
    }

    // 有的站点搜索页实际渲染的是“热门/推荐”列表（链接一堆、片名一个都不匹配），
    // 关键词只回显在 <title> 里，长度校验骗不过它。真搜索的头三条一定与关键词相关，
    // 热榜/推荐位不会，所以只看前三条做相关性判定。
    const QVector<QPair<QString, QString>> entries = extractEntries(html, detailPattern());
    if (entries.isEmpty()) {
        // 只有链接没有可读标题时，页面很可能是热榜/推荐位；不能拿来做相关性判定，
        // 更不能把这些链接当搜索结果，直接降级到下一个搜索策略。
        m_searchErrors.append(tr("策略%1 没有可读的影片标题").arg(strategy + 1));
        trySearch(strategy + 1);
        return;
    }
    QHash<QString, QString> titles;
    for (const QPair<QString, QString> &entry : entries) {
        if (!titles.contains(entry.first))
            titles.insert(entry.first, entry.second);
    }
    const QString normalizedKeyword = QString(m_keyword).remove(QRegularExpression(
        QStringLiteral("\\s")));
    if (!entries.isEmpty() && !normalizedKeyword.isEmpty()) {
        bool relevant = false;
        int checked = 0;
        for (const QPair<QString, QString> &entry : entries) {
            if (checked >= 3)
                break;
            ++checked;
            const QString title = QString(entry.second).remove(QRegularExpression(
                QStringLiteral("\\s")));
            if (title.contains(normalizedKeyword, Qt::CaseInsensitive)) {
                relevant = true;
                break;
            }
        }
        if (!relevant) {
            m_searchErrors.append(
                tr("策略%1 返回的是站点推荐位，不是「%2」的搜索结果（搜索可能已关闭）")
                    .arg(strategy + 1)
                    .arg(m_keyword));
            trySearch(strategy + 1);
            return;
        }
    }

    QSet<QString> seen;
    for (const QString &href : detailHrefs) {
        const QUrl detail = siteUrl(href);
        if (detail.isEmpty())
            continue;
        const QString key = detail.toString();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        Candidate candidate;
        candidate.detailUrl = detail;
        candidate.title = titles.value(href); // 详情页 <h1> 取到的话以详情页为准
        m_candidates.append(candidate);
        if (m_candidates.size() >= m_limit)
            break;
    }

    MVP_LOG_INFO(lcWeb) << "网页源搜索命中" << m_candidates.size() << "条" << m_root;
    if (m_validationMode) {
        finishCandidateValidation();
        return;
    }
    m_nextCursor = 0;
    m_active = 0;
    startWorkers();
}

/// @brief 解析最新/推荐列表页：无关键词，因此跳过首页相似性和标题相关性校验。
void MaccmsWebProvider::afterListing(const QString &html, bool randomMode)
{
    if (m_done)
        return;
    const QVector<QPair<QString, QString>> entries = extractEntries(html, detailPattern());
    if (entries.isEmpty()) {
        m_searchErrors.append(tr("入口没有解析到影片详情链接"));
        fetchNextLatest();
        return;
    }

    // 随机模式先打乱整页候选再截前 N，避免每次都拿到同样一排首条。
    QVector<int> order;
    order.reserve(entries.size());
    for (int i = 0; i < entries.size(); ++i)
        order.append(i);
    if (randomMode) {
        for (int i = order.size() - 1; i > 0; --i) {
            const int j = QRandomGenerator::global()->bounded(i + 1);
            std::swap(order[i], order[j]);
        }
    }

    QSet<QString> seen;
    for (int index : std::as_const(order)) {
        if (m_candidates.size() >= m_limit)
            break;
        const QPair<QString, QString> &entry = entries.at(index);
        const QUrl detail = siteUrl(entry.first);
        if (detail.isEmpty())
            continue;
        const QString key = detail.toString();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        Candidate candidate;
        candidate.detailUrl = detail;
        candidate.title = entry.second;
        m_candidates.append(candidate);
    }
    if (m_candidates.isEmpty()) {
        m_searchErrors.append(tr("入口链接都无法转换为详情地址"));
        fetchNextLatest();
        return;
    }

    MVP_LOG_INFO(lcWeb) << (randomMode ? "网页源随机推荐" : "网页源最新列表") << "命中"
                   << m_candidates.size() << "条" << m_root;
    m_nextCursor = 0;
    m_active = 0;
    startWorkers();
}

/// @brief 当前策略无结果时切下一策略；全部用尽则结束。
void MaccmsWebProvider::nextStrategyOrFinish()
{
    if (m_items.isEmpty() && m_candidates.isEmpty()) {
        const QString detail = m_searchErrors.isEmpty()
                                   ? QString()
                                   : QStringLiteral("（%1）").arg(m_searchErrors.join(QStringLiteral("；")));
        finish(tr("没有搜到结果，站点可能改版或未开放搜索%1").arg(detail));
        return;
    }
    startWorkers();
}

/// @brief 候选校验收尾：凑够目标条数或全部处理完后结束搜索。
void MaccmsWebProvider::finishCandidateValidation()
{
    if (m_done)
        return;
    m_slots.clear();
    m_filtered = 0;
    const int take = qMin(m_candidates.size(), m_limit);
    for (int i = 0; i < take; ++i) {
        const Candidate &candidate = m_candidates.at(i);
        MediaItem item;
        item.type = MediaType::Video;
        item.title = candidate.title.trimmed();
        if (item.title.isEmpty())
            item.title = tr("影片 %1").arg(i + 1);
        item.webUrl = candidate.detailUrl;
        item.posterUrl = siteUrl(candidate.poster);
        item.sourceId = m_config.id;
        item.sourceOrigin = HeaderPolicy::originOnly(QUrl(m_root));
        item.online = true;
        m_slots.append(qMakePair(i, item));
    }
    MVP_LOG_INFO(lcWeb) << "网页源试搜命中" << m_slots.size() << "条" << m_root;
    finish(QString());
}

/// @brief 启动固定数量的并发 worker 处理详情任务。
void MaccmsWebProvider::startWorkers()
{
    if (m_done)
        return;

    // 每个候选要打 1 次详情 + 1~3 次播放页；串行时 6 条就要七八秒。
    // 这里最多 4 条同时抓，既让设置里的 10/20/30/50 生效，也不把请求数放大成串行等待。
    static constexpr int kConcurrency = 4;
    while (m_active < kConcurrency && m_nextCursor < m_candidates.size()
           && m_slots.size() < m_limit) {
        auto job = QSharedPointer<Job>::create();
        job->index = m_nextCursor++;
        job->candidate = m_candidates.at(job->index);
        ++m_active;
        processJob(job);
    }

    if (m_active == 0
        && (m_nextCursor >= m_candidates.size() || m_slots.size() >= m_limit)) {
        // suggest 给了 id 但详情页全打不开：说明这个站不是 /voddetail/<id>.html 这套路径，
        // 退回 HTML 搜索链再试一遍（只看详情路径，不代表站点没有内容）
        if (m_slots.isEmpty() && m_suggestUsed && !m_htmlSearchTried) {
            m_suggestUsed = false;
            m_candidates.clear();
            m_slots.clear();
            m_nextCursor = 0;
            m_active = 0;
            m_firstFailure.clear();
            trySearch(0);
            return;
        }
        if (m_slots.isEmpty() && !m_firstFailure.isEmpty())
            finish(m_firstFailure);
        else
            finish(QString());
    }
}

/// @brief 请求详情页并解析剧集/播放地址。
void MaccmsWebProvider::processJob(const QSharedPointer<Job> &job)
{
    if (m_done || job.isNull())
        return;

    QPointer<MaccmsWebProvider> self(this);
    requestHtml(job->candidate.detailUrl, [self, job](bool ok, const QString &html) {
        if (self.isNull())
            return;
        if (!ok) {
            self->finishJob(job, false, MediaItem(), tr("详情页打不开"));
            return;
        }

        const QString pageTitle = detailTitle(html);
        if (!pageTitle.isEmpty())
            job->candidate.title = pageTitle;

        const QString poster = metaContent(html, QStringLiteral("property=\"og:image\""));
        if (!poster.isEmpty())
            job->candidate.poster = decodeEntities(poster);
        if (job->candidate.poster.isEmpty()) {
            // 多数模板没有 og:image，海报挂在 module-info-poster 块里
            const int posterPos = html.indexOf(QStringLiteral("module-info-poster"));
            if (posterPos >= 0) {
                const QString chunk = html.mid(posterPos, 900);
                QString source = firstGroup(chunk, QStringLiteral("src=\"([^\"]+)\""));
                if (source.isEmpty())
                    source = firstGroup(chunk, QStringLiteral("data-original=\"([^\"]+)\""));
                if (!source.isEmpty())
                    job->candidate.poster = decodeEntities(source);
            }
        }
        if (job->candidate.poster.isEmpty()) {
            const QString dataSrc =
                firstGroup(html, QStringLiteral("<img[^>]*data-original=\"([^\"]+)\""));
            if (!dataSrc.isEmpty())
                job->candidate.poster = decodeEntities(dataSrc);
        }
        const QString description = metaContent(html, QStringLiteral("name=\"description\""));
        if (!description.isEmpty())
            job->candidate.description = stripTags(description);

        job->candidate.year = firstGroup(html, QStringLiteral("年份[:：]\\s*(\\d{4})"));
        if (job->candidate.year.isEmpty())
            job->candidate.year = firstGroup(html, QStringLiteral(">((?:19|20)\\d{2})<"));
        job->candidate.area = firstGroup(html, QStringLiteral("地区[:：]\\s*([^<\\s]{1,12})"));
        job->candidate.genre = firstGroup(html, QStringLiteral("类型[:：]\\s*([^<]{1,24})"));
        // 详情页常见 `<span class="pic-text ...">HD</span>` / `vod_remarks`；
        // 统一归一化成品质标签，取不到就靠标题推断。
        const QString remarks =
            firstGroup(html, QStringLiteral("vod_remarks[^>]*>\\s*([^<]{1,20})<"))
            + QLatin1Char(' ')
            + firstGroup(html, QStringLiteral("pic-text[^>]*>\\s*([^<]{1,20})<"));
        job->candidate.quality = normalizedQuality(remarks, MediaType::Video);
        if (job->candidate.quality.isEmpty())
            job->candidate.quality = inferQuality(job->candidate.title, MediaType::Video);

        // 详情页里通常是整部剧的播放链接：按线路各取第一集
        const QVector<QString> plays = extractHrefs(html, self->playPattern());
        QStringList sidOrder;
        QHash<QString, QString> bySid;
        int loose = 0;
        for (const QString &play : plays) {
            const QString sid = pickSid(play, self->m_sitePlayPatterns);
            const QString key = sid.isEmpty() ? QStringLiteral("#%1").arg(loose) : sid;
            if (bySid.contains(key))
                continue;
            bySid.insert(key, play);
            sidOrder.append(key);
            ++loose;
            if (sidOrder.size() >= 4)
                break;
        }
        job->candidate.playLines.clear();
        for (const QString &key : sidOrder)
            job->candidate.playLines.append(bySid.value(key));

        if (job->candidate.playLines.isEmpty()) {
            self->finishJob(job, false, MediaItem(), tr("详情页里没有播放入口"));
            return;
        }
        MVP_LOG_INFO(lcWeb) << "详情解析" << job->candidate.title << "线路"
                   << job->candidate.playLines.size();
        job->lineIndex = 0;
        self->processPlay(job);
    });
}

/// @brief 取播放页/接口，解析出可播放的媒体直链。
void MaccmsWebProvider::processPlay(const QSharedPointer<Job> &job)
{
    if (m_done || job.isNull())
        return;
    const int lineIndex = job->lineIndex;
    if (lineIndex >= job->candidate.playLines.size() || lineIndex >= 3) {
        finishJob(job, false, MediaItem(),
                  job->firstFailure.isEmpty() ? tr("所有线路都取不到可播地址")
                                             : job->firstFailure);
        return;
    }

    const QUrl playUrl = siteUrl(job->candidate.playLines.at(lineIndex));
    QPointer<MaccmsWebProvider> self(this);
    requestHtml(playUrl, [self, job, lineIndex](bool ok, const QString &html) {
        if (self.isNull())
            return;

        auto retryOrFail = [self, job, lineIndex](const QString &reason) {
            if (job->firstFailure.isEmpty())
                job->firstFailure = reason;
            job->lineIndex = lineIndex + 1;
            if (job->lineIndex >= job->candidate.playLines.size() || job->lineIndex >= 3)
                self->finishJob(job, false, MediaItem(), job->firstFailure);
            else
                self->processPlay(job);
        };

        if (!ok) {
            retryOrFail(tr("播放页打不开"));
            return;
        }
        if (html.contains(QStringLiteral("weihu.html"))
            || html.contains(QStringLiteral("内容审核中"))) {
            self->finishJob(job, false, MediaItem(), tr("片源已下架（站点维护或审核中）"));
            return;
        }

        // 播放参数就藏在 player_aaaa 这一个变量里
        const QRegularExpression playerRe(QStringLiteral("player_aaaa\\s*=\\s*(\\{.*?\\})\\s*[;<]"),
                                          QRegularExpression::DotMatchesEverythingOption);
        const QRegularExpressionMatch playerMatch = playerRe.match(html);

        int encrypt = 0;
        QString url;
        QString from;
        QString vodName;

        if (playerMatch.hasMatch()) {
            const QByteArray json = playerMatch.captured(1).toUtf8();
            QJsonParseError parseError{};
            const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
            if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                const QJsonObject object = document.object();
                encrypt = object.value(QStringLiteral("encrypt")).toVariant().toInt();
                url = object.value(QStringLiteral("url")).toString();
                from = object.value(QStringLiteral("from")).toString();
                vodName = object.value(QStringLiteral("vod_data"))
                              .toObject()
                              .value(QStringLiteral("vod_name"))
                              .toString();
            }
        }
        if (url.isEmpty()) {
            // JSON 里带转义或单引号时退回正则取字段
            url = firstGroup(html, QStringLiteral("\"url\":\"((?:[^\"\\\\]|\\\\.)*)\""));
            if (url.isEmpty())
                url = firstGroup(html, QStringLiteral("\"url\":\"([^\"]*)\""));
            from = firstGroup(html, QStringLiteral("\"from\":\"([^\"]*)\""));
            encrypt = firstGroup(html, QStringLiteral("\"encrypt\":\"?(\\d+)")).toInt();
            vodName = firstGroup(html, QStringLiteral("\"vod_name\":\"([^\"]*)\""));
        }

        if (url.isEmpty()) {
            if (html.contains(QStringLiteral("<iframe"))) {
                self->finishJob(job, false, MediaItem(),
                                tr("该线路是第三方解析（iframe），真实地址要外部解析器"));
                return;
            }
            self->finishJob(job, false, MediaItem(), tr("播放参数为空，片源已失效"));
            return;
        }

        if (!vodName.isEmpty())
            job->candidate.title = stripTags(vodName);

        if (encrypt != 0) {
            retryOrFail(tr("播放地址已加密（encrypt=%1，线路 %2），需逆向站点播放器，暂不支持")
                            .arg(encrypt)
                            .arg(from.isEmpty() ? QStringLiteral("未知") : from));
            return;
        }

        const QString decoded = unescapeJsUrl(url);
        if (isHostPlaceholder(decoded)) {
            retryOrFail(tr("该线路只给出站点域名占位（线路 %1），真实地址由播放器动态解密，暂不支持")
                            .arg(from.isEmpty() ? QStringLiteral("未知") : from));
            return;
        }
        if (!looksLikeStream(decoded)) {
            // 后缀只能证明“像直链”，不能证明“不是直链”。CDN 常把真实媒体
            // 挂在 /play?id=... 这类无后缀地址上；先探测响应类型，避免把
            // 播放器页当媒体，也避免把可播地址直接判死。
            const QUrl media = encodeMediaUrl(decoded, HeaderPolicy::originOnly(QUrl(self->m_root)));
            if (media.isEmpty() || !media.isValid()) {
                retryOrFail(tr("播放地址无法解析"));
                return;
            }
            self->probeSuffixlessMedia(
                media, [self, job, media, retryOrFail](bool ok, const QString &reason) {
                    if (self.isNull() || self->m_done)
                        return;
                    if (!ok) {
                        retryOrFail(reason);
                        return;
                    }
                    self->deliverMedia(job, media);
                });
            return;
        }

        const QUrl media = encodeMediaUrl(decoded, HeaderPolicy::originOnly(QUrl(self->m_root)));
        if (media.isEmpty() || !media.isValid()) {
            retryOrFail(tr("播放地址无法解析"));
            return;
        }
        self->deliverMedia(job, media);
    });
}

/// @brief 对无后缀候选发 Range 0-0，只看响应头和总长度，不下载正文。
void MaccmsWebProvider::probeSuffixlessMedia(
    const QUrl &media, const std::function<void(bool, const QString &)> &done)
{
    if (m_done || m_http == nullptr) {
        done(false, tr("播放地址探测失败：网络层不可用"));
        return;
    }

    QPointer<MaccmsWebProvider> self(this);
    m_http->stream(
        media, QByteArrayLiteral("bytes=0-0"), mediaHeaders(),
        [self, done, media](QNetworkReply *reply) {
            if (self.isNull()) {
                if (reply != nullptr) {
                    reply->abort();
                    reply->deleteLater();
                }
                return;
            }
            // 探测期间被 abort/新一轮搜索作废：既不回写旧结果，也不继续链路。
            if (self->m_done) {
                if (reply != nullptr) {
                    reply->abort();
                    reply->deleteLater();
                }
                return;
            }

            const bool ok = looksLikeMediaResponse(reply);
            const int status = reply != nullptr
                ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()
                : 0;
            const QString type = reply != nullptr
                ? reply->header(QNetworkRequest::ContentTypeHeader)
                      .toString()
                      .section(QLatin1Char(';'), 0, 0)
                      .trimmed()
                : QString();
            const bool mayBePlaylist =
                !ok && (status == 200 || status == 206)
                && (type.isEmpty() || type == QLatin1String("text/plain")
                    || type == QLatin1String("application/octet-stream"));

            // 只要响应头；正文一个字节都不留，避免把大文件读进内存。
            if (reply != nullptr) {
                reply->abort();
                reply->deleteLater();
            }
            if (mayBePlaylist) {
                // 少数站点把 m3u8 以 text/plain / octet-stream 返回，且地址
                // 没有 .m3u8 后缀。再取 4KB 正文确认首行 #EXTM3U，避免把
                // 播放器页或任意文本当成媒体。
                self->probePlaylistBody(media, done);
                return;
            }
            QString reason;
            if (!ok) {
                if (status > 0) {
                    reason = tr("播放地址探测不是媒体（HTTP %1，%2）")
                                 .arg(status)
                                 .arg(type.isEmpty() ? tr("未知类型") : type);
                } else {
                    reason = tr("播放地址探测失败：连接不上媒体地址");
                }
            }
            done(ok, reason);
        },
        HeaderPolicy::originOnly(QUrl(m_root)));
}

/// @brief 对 text/plain 无后缀候选读取最多 4KB，确认是否 HLS 播放列表。
void MaccmsWebProvider::probePlaylistBody(
    const QUrl &media, const std::function<void(bool, const QString &)> &done)
{
    if (m_done || m_http == nullptr) {
        done(false, tr("播放列表探测失败：网络层不可用"));
        return;
    }

    QPointer<MaccmsWebProvider> self(this);
    m_http->fetch(
        media, QByteArrayLiteral("bytes=0-4095"), mediaHeaders(),
        [self, done](QNetworkReply *reply) {
            if (self.isNull()) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }
            if (self->m_done) {
                if (reply != nullptr)
                    reply->deleteLater();
                return;
            }

            bool ok = false;
            QString reason;
            if (reply != nullptr && reply->error() == QNetworkReply::NoError) {
                QByteArray body = reply->readAll();
                if (body.startsWith("\xEF\xBB\xBF"))
                    body.remove(0, 3);
                body = body.trimmed();
                ok = body.startsWith("#EXTM3U");
            }
            if (!ok) {
                reason = tr("播放地址探测不是媒体：文本内容不是 HLS 播放列表");
            }
            if (reply != nullptr)
                reply->deleteLater();
            done(ok, reason);
        },
        256 * 1024, HeaderPolicy::originOnly(QUrl(m_root)));
}

/// @brief 把已确认的媒体地址组装成条目并结束当前候选。
void MaccmsWebProvider::deliverMedia(const QSharedPointer<Job> &job, const QUrl &media)
{
    if (m_done || job.isNull())
        return;

    MediaItem item;
    item.type = MediaType::Video;
    item.title = job->candidate.title;
    item.url = media;
    item.webUrl = job->candidate.detailUrl;
    item.sourceOrigin = HeaderPolicy::originOnly(QUrl(m_root));
    item.sourceId = m_config.id;
    item.online = true;
    item.headers = mediaHeaders();
    item.posterUrl = siteUrl(job->candidate.poster);
    item.year = job->candidate.year;
    item.area = job->candidate.area;
    item.genre = job->candidate.genre;
    item.description = job->candidate.description;
    item.quality = job->candidate.quality;
    if (item.quality.isEmpty())
        item.quality = inferQuality(item.title, MediaType::Video);

    MVP_LOG_INFO(lcWeb) << "取到直链" << item.title << HttpClient::redactUrl(media);
    finishJob(job, true, item);
}

/// @brief 单个详情任务收尾：成功则产出条目，失败计数并在无剩余任务时结束。
void MaccmsWebProvider::finishJob(const QSharedPointer<Job> &job, bool ok, const MediaItem &item,
                                 const QString &reason)
{
    if (m_done || job.isNull())
        return;

    if (m_active > 0)
        --m_active;

    if (ok) {
        if (m_slots.size() < m_limit)
            m_slots.append(qMakePair(job->index, item));
    } else {
        ++m_filtered;
        if (m_firstFailure.isEmpty())
            m_firstFailure = reason;
        MVP_LOG_INFO(lcWeb) << "跳过" << job->candidate.title << reason;
    }
    // 已完成一条就发一次当前快照：网页源详情/播放页并发抓取，
    // 不能等最慢的那条线路结束才把已经拿到的直链交给界面。
    emitProgress();
    startWorkers();
}

/// @brief 把当前已完成条目按搜索页候选序号排序后发快照。
/// @note 只发成功条目；过滤计数一并带上，协调器按源覆盖，不会重复累加。
void MaccmsWebProvider::emitProgress()
{
    if (m_done)
        return;
    if (m_slots.isEmpty() && m_filtered == 0)
        return;

    QVector<QPair<int, MediaItem>> sorted = m_slots;
    std::sort(sorted.begin(), sorted.end(),
              [](const QPair<int, MediaItem> &left, const QPair<int, MediaItem> &right) {
                  return left.first < right.first;
              });
    QVector<MediaItem> snapshot;
    snapshot.reserve(sorted.size());
    for (const QPair<int, MediaItem> &slot : std::as_const(sorted))
        snapshot.append(slot.second);
    emit itemsReady(m_config.id, snapshot, m_filtered);
}

/// @brief 结束本轮搜索（error 为空表示成功），并做去重与条数裁剪。
void MaccmsWebProvider::finish(const QString &error)
{
    if (m_done)
        return;
    m_done = true;

    // 并发完成顺序不等于搜索页顺序；按候选序号排回搜索页原始顺序。
    std::sort(m_slots.begin(), m_slots.end(),
              [](const QPair<int, MediaItem> &left, const QPair<int, MediaItem> &right) {
                  return left.first < right.first;
              });
    m_items.clear();
    m_items.reserve(m_slots.size());
    for (const QPair<int, MediaItem> &slot : m_slots)
        m_items.append(slot.second);

    MVP_LOG_INFO(lcWeb) << "网页源" << m_config.id << "结果" << m_items.size() << "条，跳过"
                  << m_filtered << "条" << (error.isEmpty() ? QStringLiteral("成功") : error);
    emit finished(m_config.id, m_items, m_filtered, error);
}
