/// @file SourceProbe.cpp
/// @brief 搜索源探查器：抓首页候选入口、按规则识别接口/网页型源，并试搜验真。
#include "net/SourceProbe.h"
#include "util/Logging.h"

#include "net/ConfigSearchProvider.h"
#include "net/HttpClient.h"
#include "net/MaccmsWebProvider.h"
#include "net/MusicWebProvider.h"
#include "net/NetLimits.h"
#include "net/ProbeWords.h"
#include "util/HtmlEncoding.h"
#include "util/NetworkAddressPolicy.h"

#include <QCryptographicHash>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

Q_LOGGING_CATEGORY(lcProbe, "mvp.net.probe")

namespace {

// 候选时间不再写死：路径表外置后条数会变，预算按“候选条数 × 单条额度 + 固定开销”
// 算，旧标定值只当下限，抬头 60 秒。单条额度取单次候选下限 2.5 秒，
// 保证“每一条内置路径都至少有机会被真正试一次”。
constexpr int kCandidateAllowanceMs = 2500;
constexpr int kProbeBaseMs = 6000;        // 首页 + 首页线索 + 一次试搜的固定开销
constexpr int kProbeBudgetCeiling = 60000; // 词表被灌爆时的总上限
constexpr int kBudgetFloorVideo = 24000;   // 旧标定的影视预算
constexpr int kBudgetFloorMusic = 32000;   // 旧标定的音乐预算
constexpr int kBudgetFloorAuto = 40000;    // 旧标定的自动识别预算
constexpr int kRequestTimeoutMs = 6000; // 单次请求超时
// 候选多、预算固定时，按“剩余时间 / 剩余候选”均分；低于这个值就不再压，
// 否则慢站每条只给几百毫秒，等于必然失败。
constexpr int kCandidateMinTimeoutMs = 2500;
constexpr int kWebValidationTimeoutMs = 8000; // 网页型影视只做轻量试搜
// 网页型音乐要抓搜索页 + 两条详情页，给 12 秒（详情页大多 1~2 秒回）。
constexpr int kMusicWebValidationTimeoutMs = 12000;
// 网页型试搜最多做几次：入口模板可能有 2~3 条、关键词还会换一次，
// 不封顶的话单站能跑到几分钟，批量探测会被一条卡住。
constexpr int kMusicWebValidationMax = 4;
// 导航搜索页只用来补一个表单，不属于核心探测步骤，给 6 秒就够；
// 超时后按“没找到入口”继续走，不能拖住整轮探测。
constexpr int kMusicWebNavTimeoutMs = 6000;
// 网页型音乐的试搜关键词不再写死在代码里：来自探测词典（内置 probe-rules.json
// 的 validateKeywords 段，加上用户在解析器配置面板里追加的词），保持内置词在前。
// 先用中文曲名：国内站一定把它当歌名搜，结果页才能看出“按关键词搜”是否真的生效；
// 搜空再换下一个词（部分站只对英文词有结果，或必须完整曲名才返回）。
const QStringList musicWebKeywords()
{
    // 词典被用户全部禁用或文件损坏时也要能试搜一次，不能拿空词表去搜。
    const QStringList configured = ProbeWords::musicValidationKeywords();
    if (configured.isEmpty())
        return {QStringLiteral("夜曲")};
    return configured;
}

/// 影视试搜词同样来自探测词典（validateKeywords 段里 type=video 的词），
/// 不再把“电影 / 电视剧 / 庆余年”写死在三个调用点。顺序即三轮校验的顺序。
const QStringList videoWebKeywords()
{
    const QStringList configured = ProbeWords::videoValidationKeywords();
    if (configured.isEmpty())
        return {QStringLiteral("电影"), QStringLiteral("电视剧"), QStringLiteral("庆余年")};
    return configured;
}
// 内置路径条数已经外置（影视/音乐各一份），候选上限也就不再写死：直接取实际候选
// 条数，另给首页线索和用户自定义路径留余量。写死 16/30 时，路径表一加词就会
// 把尾部候选截断。
constexpr const char *kWebFallbackMarker = "__MVP_MACCM_WEB__";

QString renderUrl(const QString &tpl, const QString &keyword, int limit)
{
    QString text = tpl;
    text.replace(QStringLiteral("{keyword}"),
                 QString::fromUtf8(QUrl::toPercentEncoding(keyword)));
    text.replace(QStringLiteral("{limit}"), QString::number(limit));
    return text;
}

/// 词表命中计数：强词单独命中就成立，弱词必须凑够两个不同的。
/// 英语站名/后缀类词（music、mp3、m3u8）在宣传页、应用下载页同样常见，
/// 单个命中就把站点判成音乐站/影视站，是 12-10 语料里 20 条误判的主因。
bool wordListHits(const QVector<ProbeWords::Entry> &words, const QString &lower,
                  const QString &path)
{
    int weakHits = 0;
    for (const ProbeWords::Entry &word : words) {
        const QString needle = word.text.toLower();
        const bool hit = lower.contains(needle) || (!path.isEmpty() && path.contains(needle));
        if (!hit)
            continue;
        if (!word.weak)
            return true;
        ++weakHits;
        if (weakHits >= 2)
            return true;
    }
    return false;
}

/// 把首页里抓到的接口地址补成“能带关键词搜索”的模板。
/// 影视沿用 ac/wd；音乐按接口族补 query/q/search/name/searchTerm 等参数。
QString appendProbeQuery(QString location, MediaType type)
{
    location = location.trimmed();
    if (location.isEmpty())
        return {};
    location.replace(QStringLiteral("\\/"), QStringLiteral("/"));
    const int fragment = location.indexOf(QLatin1Char('#'));
    if (fragment >= 0)
        location.truncate(fragment);

    const bool music = (type == MediaType::Music);
    const QString lower = location.toLower();
    auto add = [&location](const QString &pair) {
        if (location.endsWith(QLatin1Char('?')) || location.endsWith(QLatin1Char('&')))
            location += pair;
        else if (location.contains(QLatin1Char('?')))
            location += QLatin1Char('&') + pair;
        else
            location += QLatin1Char('?') + pair;
    };
    auto has = [&location](const QString &key) {
        return location.contains(key + QLatin1Char('='), Qt::CaseInsensitive);
    };

    if (location.contains(QLatin1String("{keyword}"))) {
        if (!music)
            return location;
    } else {
        // 用户可能直接粘贴了一条带示例关键词的搜索地址。把固定值换成占位符，
        // 比丢掉这条地址更有用；音乐接口的关键词参数名很多，不能只认 wd。
        const QStringList names = {
            QStringLiteral("wd"), QStringLiteral("q"), QStringLiteral("query"),
            QStringLiteral("searchTerm"), QStringLiteral("search"),
            QStringLiteral("term"), QStringLiteral("name"), QStringLiteral("filter"),
            QStringLiteral("keyword"), QStringLiteral("w"), QStringLiteral("s")
        };
        QRegularExpression re(
            QStringLiteral("([?&])(") + names.join(QLatin1Char('|')) + QStringLiteral(")=[^&]*"),
            QRegularExpression::CaseInsensitiveOption);
        if (re.match(location).hasMatch())
            location.replace(re, QStringLiteral("\\1\\2={keyword}"));
    }

    if (!music) {
        if (location.contains(QLatin1String("{keyword}")))
            return location;
        if (location.contains(QLatin1String("wd="), Qt::CaseInsensitive)) {
            QRegularExpression wdRe(QStringLiteral("([?&])wd=[^&]*"),
                                    QRegularExpression::CaseInsensitiveOption);
            location.replace(wdRe, QStringLiteral("\\1wd={keyword}"));
            return location;
        }
        if (location.contains(QLatin1String("/index.php/ajax/data"))) {
            if (!has(QStringLiteral("mid")))
                add(QStringLiteral("mid=1"));
            if (!has(QStringLiteral("limit")))
                add(QStringLiteral("limit={limit}"));
            add(QStringLiteral("wd={keyword}"));
            return location;
        }
        if (location.contains(QLatin1String("ac="), Qt::CaseInsensitive)) {
            add(QStringLiteral("wd={keyword}"));
            return location;
        }
        add(QStringLiteral("ac=detail&wd={keyword}"));
        return location;
    }

    // 音乐：先按接口族补齐各自的关键词/分页参数；已经带 {keyword} 的路径也要补，
    // 否则 Subsonic 的 /rest/search3 会缺 f=json，只能返回 XML。
    if (lower.contains(QLatin1String("/rest/search"))) {
        if (!has(QStringLiteral("query")))
            add(QStringLiteral("query={keyword}"));
        if (!has(QStringLiteral("songCount")))
            add(QStringLiteral("songCount={limit}"));
        QRegularExpression fRe(QStringLiteral("([?&])f=[^&]*"),
                               QRegularExpression::CaseInsensitiveOption);
        if (fRe.match(location).hasMatch())
            location.replace(fRe, QStringLiteral("\\1f=json"));
        else
            add(QStringLiteral("f=json"));
        return location;
    }
    if (lower.contains(QLatin1String("/v1/tracks/search"))) {
        // Audius 的搜索接口用 query 而不是 q；app_name 是匿名调用必需的标识，
        // 缺了会返回 400，探测会误判成“接口不可用”。
        if (!has(QStringLiteral("query")))
            add(QStringLiteral("query={keyword}"));
        if (!has(QStringLiteral("app_name")))
            add(QStringLiteral("app_name=MVP"));
        if (!has(QStringLiteral("limit")))
            add(QStringLiteral("limit={limit}"));
        return location;
    }
    if (lower.contains(QLatin1String("/api/query"))) {
        if (!has(QStringLiteral("f")))
            add(QStringLiteral("f=json"));
        if (!has(QStringLiteral("search")))
            add(QStringLiteral("search={keyword}"));
        if (!has(QStringLiteral("limit")))
            add(QStringLiteral("limit={limit}"));
        return location;
    }
    if (lower.contains(QLatin1String("/api/v1/tracks"))
        || lower.contains(QLatin1String("/api/v1/albums"))
        || lower.contains(QLatin1String("/api/v1/artists"))) {
        if (!has(QStringLiteral("q")))
            add(QStringLiteral("q={keyword}"));
        if (!has(QStringLiteral("page_size")))
            add(QStringLiteral("page_size={limit}"));
        return location;
    }
    if (lower.contains(QLatin1String("/api/v2/albums"))) {
        if (!has(QStringLiteral("q")))
            add(QStringLiteral("q={keyword}"));
        return location;
    }
    if (lower.contains(QLatin1String("/items"))) {
        if (!has(QStringLiteral("searchTerm")))
            add(QStringLiteral("searchTerm={keyword}"));
        if (!has(QStringLiteral("IncludeItemTypes")))
            add(QStringLiteral("IncludeItemTypes=Audio"));
        if (!has(QStringLiteral("Limit")))
            add(QStringLiteral("Limit={limit}"));
        return location;
    }
    if (lower.contains(QLatin1String("/wp-json/wp/v2/search"))) {
        if (!has(QStringLiteral("search")))
            add(QStringLiteral("search={keyword}"));
        if (!has(QStringLiteral("per_page")))
            add(QStringLiteral("per_page={limit}"));
        return location;
    }
    if (lower.contains(QLatin1String("/ajax/search"))) {
        if (!has(QStringLiteral("keyword")))
            add(QStringLiteral("keyword={keyword}"));
        if (!has(QStringLiteral("limit")))
            add(QStringLiteral("limit={limit}"));
        return location;
    }
    // 通用 /search 与 /api/search：优先 q；如果已经有 term/search/query/keyword
    // 就不要再塞 q，避免 iTunes 这类接口同时收到 term 和 q。
    if (lower.contains(QLatin1String("/search"))) {
        const bool hasKeyword = has(QStringLiteral("q")) || has(QStringLiteral("query"))
                                || has(QStringLiteral("searchTerm")) || has(QStringLiteral("search"))
                                || has(QStringLiteral("term")) || has(QStringLiteral("name"))
                                || has(QStringLiteral("keyword")) || has(QStringLiteral("w"))
                                || has(QStringLiteral("s"));
        if (!hasKeyword)
            add(QStringLiteral("q={keyword}"));
        if (!has(QStringLiteral("limit")))
            add(QStringLiteral("limit={limit}"));
        return location;
    }

    add(QStringLiteral("q={keyword}&limit={limit}"));
    return location;
}

/// Subsonic/Navidrome 的搜索结果通常只有歌曲 id，没有直链。
/// 把 /rest/search3?u=...&p=... 改写成 /rest/stream?id={id}&u=...，
/// 交给 ConfigMapper 的 @ 模板在运行时替换 {id}。
QString restStreamTemplate(const QString &searchUrl)
{
    const QUrl url(searchUrl);
    if (!url.isValid())
        return {};
    QString path = url.path();
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    if (!path.contains(QLatin1String("/rest/search"), Qt::CaseInsensitive))
        return {};
    const QString originalPath = path;
    path.replace(QRegularExpression(QStringLiteral("/rest/search(?:2|3)?$"),
                                    QRegularExpression::CaseInsensitiveOption),
                 QStringLiteral("/rest/stream"));
    if (path == originalPath)
        return {};

    QString origin = url.scheme() + QStringLiteral("://") + url.host();
    if (url.port() > 0)
        origin += QLatin1Char(':') + QString::number(url.port());

    QStringList params;
    params << QStringLiteral("id={id}");
    const QUrlQuery query(url);
    for (const QString &key : {QStringLiteral("u"), QStringLiteral("p"),
                               QStringLiteral("t"), QStringLiteral("s"),
                               QStringLiteral("v"), QStringLiteral("c")}) {
        if (query.hasQueryItem(key)) {
            params << key + QLatin1Char('=')
                          + QString::fromUtf8(QUrl::toPercentEncoding(query.queryItemValue(key)));
        }
    }
    return origin + path + QLatin1Char('?') + params.join(QLatin1Char('&'));
}

bool looksLikeApiPath(const QString &path)
{
    const QString lower = path.toLower();
    return lower.contains(QLatin1String("provide/vod"))
           || lower.contains(QLatin1String("/inc/api"))
           || lower.contains(QLatin1String("ajax/data"))
           || lower.contains(QLatin1String("api.php"))
           || lower.contains(QLatin1String("/rest/"))
           || lower.contains(QLatin1String("/wp-json/"))
           || lower.contains(QLatin1String("/v1/tracks/search"))
           || lower.contains(QLatin1String("/api/v1/"))
           || lower.contains(QLatin1String("/api/v2/"))
           || lower.contains(QLatin1String("/api/query"))
           || lower.contains(QLatin1String("/api/search"))
           || lower.contains(QLatin1String("/items"))
           || lower.contains(QLatin1String("/search/hints"))
           || lower.contains(QLatin1String("/search"));
}

/// 首页 HTML/JS 里经常直接写着采集接口，先把它抓出来，
/// 比盲试内置路径更可靠，也能覆盖 /inc/api.php、/from/xxx/ 这类非标准路径。
QStringList extractHomeApiHints(const QString &html)
{
    QString normalized = html;
    normalized.replace(QStringLiteral("\\/"), QStringLiteral("/"));
    QRegularExpression re(
        QStringLiteral("(/api\\.php/provide/vod(?:/from/[A-Za-z0-9_]+)?"
                       "(?:/at/(?:json|xml))?/?"
                       "|/inc/api(?:_mac10|_mac_m3u8)?\\.php"
                       "|/index\\.php/ajax/data"
                       "|/rest/search(?:2|3)?"
                       "|/v1/tracks/search"
                       "|/api/v(?:1|2)/(?:tracks|albums|artists)"
                       "|/api/query"
                       "|/api/search"
                       "|/Items)"),
        QRegularExpression::CaseInsensitiveOption);
    QStringList hints;
    QRegularExpressionMatchIterator it = re.globalMatch(normalized);
    while (it.hasNext() && hints.size() < 10) {
        const QString path = it.next().captured(1);
        if (!hints.contains(path))
            hints.append(path);
    }
    return hints;
}

/// 二次关键词校验：两次返回完全同一组标题，说明接口忽略了 wd，
/// 只能列目录、不能按关键词搜索，不能当作可搜索源保存。
bool sameResultTitles(const QVector<MediaItem> &first, const QVector<MediaItem> &second)
{
    if (first.size() != second.size() || first.isEmpty())
        return false;
    // 必须按“标题出现次数”比较：只比较集合会把 A,A,B 与 A,B,B 误判成同一组，
    // 结果是顺序/重复变化被当成固定列表，或者反过来漏判。
    QHash<QString, int> counts;
    counts.reserve(second.size());
    for (const MediaItem &item : second)
        ++counts[item.title.trimmed()];
    for (const MediaItem &item : first) {
        const QString title = item.title.trimmed();
        auto it = counts.find(title);
        if (it == counts.end() || it.value() <= 0)
            return false;
        --it.value();
    }
    for (int count : counts) {
        if (count != 0)
            return false;
    }
    return true;
}

QUrl originOf(const QUrl &url)
{
    QUrl origin;
    origin.setScheme(url.scheme());
    origin.setHost(url.host());
    origin.setPort(url.port());
    return origin;
}

struct FieldSample
{
    QString key;
    QStringList values;
};

void addFieldSample(QVector<FieldSample> *samples, QHash<QString, int> *index,
                    const QString &key, const QJsonValue &value)
{
    if (samples->size() >= 80)
        return;
    int slot = index->value(key, -1);
    if (slot < 0) {
        FieldSample sample;
        sample.key = key;
        samples->append(sample);
        slot = samples->size() - 1;
        index->insert(key, slot);
    }
    if (value.isString()) {
        const QString text = value.toString();
        if (!text.isEmpty())
            samples->operator[](slot).values.append(text);
    } else if (value.isDouble()) {
        samples->operator[](slot).values.append(QString::number(value.toDouble()));
    }
}

void collectObjectSamples(const QJsonObject &object, const QString &prefix, int depth,
                          QVector<FieldSample> *samples, QHash<QString, int> *index)
{
    if (depth > 3 || samples->size() >= 80)
        return;
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const QString key = prefix.isEmpty() ? it.key() : prefix + QLatin1Char('.') + it.key();
        const QJsonValue value = it.value();
        if (value.isString() || value.isDouble()) {
            addFieldSample(samples, index, key, value);
        } else if (value.isObject()) {
            collectObjectSamples(value.toObject(), key, depth + 1, samples, index);
        } else if (value.isArray()) {
            const QJsonArray array = value.toArray();
            for (int i = 0; i < qMin(array.size(), 2); ++i) {
                const QJsonValue child = array.at(i);
                const QString childKey = key + QLatin1Char('[') + QString::number(i) + QLatin1Char(']');
                if (child.isObject())
                    collectObjectSamples(child.toObject(), childKey, depth + 1, samples, index);
                else if (child.isString() && !child.toString().isEmpty())
                    addFieldSample(samples, index, childKey, child);
            }
        }
    }
}

/// 取前几条对象的字段样本，用来猜哪个字段是标题、播放地址……
/// 音乐接口的标题/直链经常在嵌套对象里（stream.url、files[0].download_url、
/// album.name、artists[0].name），只收顶层字段会漏掉，因此这里按路径展开。
QVector<FieldSample> collectSamples(const QJsonArray &items)
{
    QVector<FieldSample> samples;
    QHash<QString, int> index;
    const int take = qMin(items.size(), 5);
    for (int i = 0; i < take; ++i) {
        if (!items.at(i).isObject())
            continue;
        collectObjectSamples(items.at(i).toObject(), QString(), 0, &samples, &index);
    }
    return samples;
}

bool looksNumeric(const QString &value)
{
    const QString trimmed = value.trimmed();
    if (trimmed.isEmpty())
        return false;
    bool ok = false;
    trimmed.toDouble(&ok);
    return ok;
}

/// requireText=true 时跳过“值全是数字”的字段，
/// 避免把 artistId / albumId 这类 id 当成作者或标题。
QString pickKey(const QVector<FieldSample> &samples, const QStringList &needles,
                const QSet<QString> &exclude = {}, bool requireText = false)
{
    auto usable = [&](const FieldSample &sample) {
        if (exclude.contains(sample.key))
            return false;
        if (!requireText)
            return true;
        if (sample.values.isEmpty())
            return false;
        for (const QString &value : sample.values) {
            if (!looksNumeric(value))
                return true;
        }
        return false;
    };

    // 先按“完全等于”匹配，再退回“包含”
    for (const QString &needle : needles) {
        for (const FieldSample &sample : samples) {
            if (!usable(sample))
                continue;
            if (sample.key.compare(needle, Qt::CaseInsensitive) == 0)
                return sample.key;
        }
    }
    for (const QString &needle : needles) {
        for (const FieldSample &sample : samples) {
            if (!usable(sample))
                continue;
            if (sample.key.toLower().contains(needle))
                return sample.key;
        }
    }
    return QString();
}

bool looksPlayable(const QString &value)
{
    const QString lower = value.toLower();
    return lower.contains(QLatin1String(".m3u8")) || lower.contains(QLatin1String(".mp4"))
           || lower.contains(QLatin1String(".mp3")) || lower.contains(QLatin1String(".m4a"))
           || lower.contains(QLatin1String(".flac")) || lower.contains(QLatin1String(".aac"))
           || lower.contains(QLatin1String(".ogg")) || lower.contains(QLatin1String(".opus"))
           || lower.contains(QLatin1String(".wma")) || lower.contains(QLatin1String(".aiff"));
}

/// 音乐接口的直链字段经常没有 .mp3 后缀（电台 url_resolved、Audius stream.url、
/// Subsonic 的 stream 端点），所以还要按字段名判断；但绝不能把文件名当直链。
bool looksPlayableMusic(const QString &value, const QString &fieldKey)
{
    const QString text = value.trimmed();
    const QString lower = text.toLower();
    if (!lower.startsWith(QLatin1String("http")) && !lower.startsWith(QLatin1String("//")))
        return false;

    const QString key = fieldKey.toLower();
    if (key.contains(QLatin1String("filename")) || key.contains(QLatin1String("file_name"))
        || key.contains(QLatin1String("upload_name")) || key.contains(QLatin1String("page_url"))
        || key.contains(QLatin1String("weburl")) || key.contains(QLatin1String("permalink")))
        return false;

    if (looksPlayable(text))
        return true;
    return key.contains(QLatin1String("url_resolved"))
           || key.contains(QLatin1String("stream.url"))
           || key.contains(QLatin1String("stream_url"))
           || key.contains(QLatin1String("previewurl"))
           || key.contains(QLatin1String("preview_url"))
           || key.contains(QLatin1String("download_url"))
           || key.contains(QLatin1String("listen_url"))
           || key.contains(QLatin1String("playurl"))
           || key.contains(QLatin1String("play_url"))
           || lower.contains(QLatin1String("/listen/"))
           || lower.contains(QLatin1String("/stream/"));
}

struct StreamPick
{
    QString key;
    QString kind;   // direct / episodes
};

/// 播放地址字段：优先认带 ".m3u8/.mp3/..." 或 "名称$地址#..." 形态的字段，
/// 音乐还要认 url_resolved、stream.url、download_url 这类没有后缀的直链字段，
/// 这样不会把详情页链接或 orig_filename 误当成播放地址。
StreamPick pickStream(const QVector<FieldSample> &samples, MediaType type)
{
    StreamPick best;
    int bestScore = 0;
    for (const FieldSample &sample : samples) {
        const QString keyLower = sample.key.toLower();
        if (keyLower.contains(QLatin1String("filename"))
            || keyLower.contains(QLatin1String("file_name"))
            || keyLower.contains(QLatin1String("upload_name"))
            || keyLower.contains(QLatin1String("page_url")))
            continue;
        int score = 0;
        QString kind;
        QStringList sampleValues = sample.values.mid(0, 3);
        for (const QString &value : sampleValues) {
            const QString text = value.trimmed();
            if (text.contains(QLatin1String("$$$"))
                || (text.contains(QLatin1Char('#')) && text.contains(QLatin1String("http")))
                || text.contains(QLatin1String("$http"))) {
                score = qMax(score, 3);
                kind = QStringLiteral("episodes");
            } else if (type == MediaType::Music) {
                // 音乐不能回退到“只要值里含 .mp3 就算直链”：Subsonic 的 path
                // 是本地文件路径（Artist/Album/01.mp3），不是可请求的播放地址。
                if (looksPlayableMusic(text, sample.key)) {
                    score = qMax(score, 2);
                    // 同一站点同时有 url 和 url_resolved 时优先取 resolved 版本；
                    // 电台的 url 可能是 http 跳转地址，url_resolved 才是最终流。
                    if (keyLower.contains(QLatin1String("url_resolved"))
                        || keyLower.contains(QLatin1String("stream.url"))
                        || keyLower.contains(QLatin1String("stream_url"))
                        || keyLower.contains(QLatin1String("previewurl"))
                        || keyLower.contains(QLatin1String("preview_url"))
                        || keyLower.contains(QLatin1String("download_url"))
                        || keyLower.contains(QLatin1String("listen_url"))
                        || keyLower.contains(QLatin1String("playurl"))
                        || keyLower.contains(QLatin1String("play_url"))) {
                        score = qMax(score, 3);
                    }
                    if (kind.isEmpty())
                        kind = QStringLiteral("direct");
                }
            } else if (looksPlayable(text)) {
                score = qMax(score, 2);
                if (kind.isEmpty())
                    kind = QStringLiteral("direct");
            }
        }
        // 同分时优先字段名里带 play 的，避免抓到 "picUrl" 之类
        if (score > bestScore
            || (score == bestScore && score > 0
                && keyLower.contains(QLatin1String("play")))) {
            bestScore = score;
            best.key = sample.key;
            best.kind = kind;
        }
    }
    return best;
}

/// 从返回数据反推这到底是影视站还是音乐站：
/// 分集列表 / m3u8 / mp4 / vod_* 字段算影视，音频后缀 / 歌手类字段算音乐。
/// 两边都没线索时，用候选路径自带的类型兜底。
MediaType detectType(const QVector<FieldSample> &samples, const StreamPick &stream,
                     MediaType fallback)
{
    int videoScore = 0;
    int musicScore = 0;

    if (stream.kind == QLatin1String("episodes"))
        videoScore += 5;

    for (const FieldSample &sample : samples) {
        const QString key = sample.key.toLower();
        if (key.startsWith(QLatin1String("vod_")) || key.contains(QLatin1String("episode"))
            || key.contains(QLatin1String("season")) || key.contains(QLatin1String("movie"))) {
            videoScore += 2;
        }
        if (key.contains(QLatin1String("artist")) || key.contains(QLatin1String("track"))
            || key.contains(QLatin1String("album")) || key.contains(QLatin1String("song"))
            || key.contains(QLatin1String("previewurl")) || key.contains(QLatin1String("url_resolved"))
            || key.contains(QLatin1String("listen_url")) || key.contains(QLatin1String("stream.url"))
            || key.contains(QLatin1String("upload_name"))) {
            musicScore += 2;
        }

        const QStringList values = sample.values.mid(0, 3);
        for (const QString &value : values) {
            const QString text = value.toLower();
            // .m3u8 既可能是视频切片，也可能是电台/音乐的 HLS 流。
            // 用户已经明确选音乐时，不能仅凭 .m3u8 把电台源改判成影视。
            const bool hlsOnly = text.contains(QLatin1String(".m3u8"));
            if (text.contains(QLatin1String(".mp4")) || text.contains(QLatin1String(".flv"))
                || text.contains(QLatin1String(".mkv"))
                || (hlsOnly && fallback != MediaType::Music)) {
                videoScore += 3;
            }
            if (text.contains(QLatin1String(".mp3")) || text.contains(QLatin1String(".m4a"))
                || text.contains(QLatin1String(".flac")) || text.contains(QLatin1String(".aac"))
                || text.contains(QLatin1String(".ogg")) || text.contains(QLatin1String(".wav"))
                || text.contains(QLatin1String(".opus"))) {
                musicScore += 3;
            }
        }
    }

    if (videoScore > musicScore)
        return MediaType::Video;
    if (musicScore > videoScore)
        return MediaType::Music;
    return fallback;
}

/// 数组能否当“条目列表”的候选：首元素必须是对象，且至少有一个标量字段。
/// 只有嵌套列表的对象（如 `[{"list":[...]}]`）属于包装层，不能当成结果数组。
int itemFieldCount(const QJsonArray &array)
{
    if (array.isEmpty() || !array.first().isObject())
        return 0;
    int count = 0;
    const QJsonObject first = array.first().toObject();
    for (auto it = first.constBegin(); it != first.constEnd(); ++it) {
        if (!it.value().isArray() && !it.value().isObject())
            ++count;
    }
    return count;
}

/// 包装层数组的特征：首元素里的标量字段只有 total/count/code 这类分页或状态
/// 元数据，真正的条目在它内部的数组里。结果项也可能带一个很大的 episodes/
/// tracks 数组，但结果项还有 title/vod_name 等业务字段，不能继续下钻，否则
/// 会把 10 条结果识别成第 1 条结果里的 50 个播放片段。
bool isWrapperArray(const QJsonArray &array)
{
    if (array.isEmpty() || !array.first().isObject())
        return false;
    static const QSet<QString> metadataKeys = {
        QStringLiteral("total"), QStringLiteral("count"), QStringLiteral("page"),
        QStringLiteral("pages"), QStringLiteral("pagecount"), QStringLiteral("size"),
        QStringLiteral("limit"), QStringLiteral("offset"), QStringLiteral("code"),
        QStringLiteral("status"), QStringLiteral("success"), QStringLiteral("message"),
        QStringLiteral("msg"), QStringLiteral("hasmore"), QStringLiteral("more"),
        QStringLiteral("totalcount"), QStringLiteral("totalpage"),
    };
    const QJsonObject first = array.first().toObject();
    bool hasChildArray = false;
    for (auto it = first.constBegin(); it != first.constEnd(); ++it) {
        if (it.value().isArray()) {
            hasChildArray = true;
            continue;
        }
        if (it.value().isObject())
            continue;
        if (!metadataKeys.contains(it.key().toLower()))
            return false;
    }
    return hasChildArray;
}

/// 在 JSON 里找最像“条目列表”的数组，并生成带数组索引的路径（如 `[0].list`）。
/// 根为 `[{"list":[...]}]` 这类包装层时继续向下扫描，避免只把外层 1 条当结果；
/// 索引路径可直接交给 ConfigMapper::valueAtPath。
void scanArrays(const QJsonValue &node, const QString &path, int depth, int *bestScore,
                QJsonArray *best, QString *bestPath, int *budget)
{
    if (depth > 6 || budget == nullptr || *budget <= 0)
        return;
    --*budget;
    if (node.isArray()) {
        const QJsonArray array = node.toArray();
        const int fields = itemFieldCount(array);
        // 条目数优先；条目数相同时字段更丰富的一层更像真实结果列表。
        const int score = fields > 0 ? array.size() * 32 + qMin(fields, 31) : -1;
        if (score > *bestScore) {
            *bestScore = score;
            *best = array;
            *bestPath = path;
        }
        if (!isWrapperArray(array))
            return;
        // 包装层通常只有 1 条对象；仍限制每层扫描数量，避免异常数据放大耗时。
        const int scanCount = qMin(array.size(), 16);
        for (int i = 0; i < scanCount; ++i) {
            const QString child = path + QLatin1Char('[') + QString::number(i)
                                  + QLatin1Char(']');
            scanArrays(array.at(i), child, depth + 1, bestScore, best, bestPath, budget);
        }
        return;
    }
    if (node.isObject()) {
        const QJsonObject object = node.toObject();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            const QString child = path.isEmpty() ? it.key() : path + QLatin1Char('.') + it.key();
            scanArrays(it.value(), child, depth + 1, bestScore, best, bestPath, budget);
        }
    }
}

/// Subsonic/Navidrome 认证失败时 HTTP 仍是 200，只在正文里给
/// {"subsonic-response":{"status":"failed","error":{"code":40}}}。
/// 不单独识别就会误报成“JSON 没有结果数组”。
bool subsonicAuthFailure(const QJsonValue &root)
{
    if (!root.isObject())
        return false;
    const QJsonValue sub = root.toObject().value(QStringLiteral("subsonic-response"));
    if (!sub.isObject())
        return false;
    return sub.toObject().value(QStringLiteral("status")).toString()
               .compare(QLatin1String("failed"), Qt::CaseInsensitive) == 0;
}

/// @brief 根据已识别出的结果数组、字段与播放地址形态组装建议配置。
/// @note 站点 id 使用域名 + 输入路径的截断哈希，避免同一 host 的多个接口互相覆盖。
SourceConfig buildSuggestedConfig(const QString &tpl,
                                 const QVector<FieldSample> &samples,
                                 const QString &itemsPath,
                                 const QString &titleKey,
                                 const StreamPick &stream,
                                 const QString &subsonicIdKey,
                                 const QString &subsonicStreamSpec,
                                 MediaType detected,
                                 const QUrl &origin,
                                 const QUrl &site,
                                 const QString &siteName)
{
    SourceConfig config;
    // 同一个 host 上可能挂多个接口（例如 /api.php 与 /index.php），
    // 只用 host 生成 id 会互相覆盖；把站点路径一起算进 8 位哈希。
    const QByteArray identity = (origin.toString() + site.path()).toUtf8();
    const QString suffix = QString::fromLatin1(
        QCryptographicHash::hash(identity, QCryptographicHash::Sha1).toHex().left(8));
    config.id = QStringLiteral("site_")
                + origin.host().replace(QLatin1Char('.'), QLatin1Char('_'))
                + QLatin1Char('_') + suffix;
    config.name = siteName.isEmpty() ? origin.host() : siteName;
    config.enabled = true;
    config.kind = QStringLiteral("config");
    config.method = QStringLiteral("GET");
    config.mediaType = detected;
    config.urlTemplate = tpl;
    config.itemsPath = itemsPath;
    config.streamKind = stream.kind.isEmpty() ? QStringLiteral("direct") : stream.kind;
    config.headers.insert(QStringLiteral("Referer"),
                          origin.toString() + QLatin1Char('/'));
    config.fields.insert(QStringLiteral("title"), titleKey);
    config.fields.insert(QStringLiteral("streamUrl"),
                         subsonicStreamSpec.isEmpty() ? stream.key : subsonicStreamSpec);

    QSet<QString> used{titleKey};
    if (!stream.key.isEmpty())
        used.insert(stream.key);
    else if (!subsonicIdKey.isEmpty())
        used.insert(subsonicIdKey);

    const QString artistKey =
        pickKey(samples, {QStringLiteral("artistname"), QStringLiteral("artist"),
                          QStringLiteral("artist.name"), QStringLiteral("uploader"),
                          QStringLiteral("singer"), QStringLiteral("author"),
                          QStringLiteral("vod_actor"), QStringLiteral("performer")}, used, true);
    if (!artistKey.isEmpty()) {
        config.fields.insert(QStringLiteral("artist"), artistKey);
        used.insert(artistKey);
    }

    const QString posterKey =
        pickKey(samples, {QStringLiteral("vod_pic"), QStringLiteral("pic"),
                          QStringLiteral("cover"), QStringLiteral("cover_xl"),
                          QStringLiteral("album.cover"), QStringLiteral("artworkurl100"),
                          QStringLiteral("artwork_url"), QStringLiteral("image_url"),
                          QStringLiteral("poster"), QStringLiteral("thumb"),
                          QStringLiteral("thumbnail"), QStringLiteral("image")}, used);
    if (!posterKey.isEmpty()) {
        config.fields.insert(QStringLiteral("posterUrl"), posterKey);
        used.insert(posterKey);
    }

    const QString yearKey =
        pickKey(samples, {QStringLiteral("vod_year"), QStringLiteral("year")}, used);
    if (!yearKey.isEmpty()) {
        config.fields.insert(QStringLiteral("year"), yearKey);
        used.insert(yearKey);
    }

    const QString areaKey =
        pickKey(samples, {QStringLiteral("vod_area"), QStringLiteral("area"),
                          QStringLiteral("region"), QStringLiteral("country")}, used);
    if (!areaKey.isEmpty()) {
        config.fields.insert(QStringLiteral("area"), areaKey);
        used.insert(areaKey);
    }

    const QString genreKey =
        pickKey(samples, {QStringLiteral("vod_class"), QStringLiteral("class"),
                          QStringLiteral("cate"), QStringLiteral("category"),
                          QStringLiteral("genre"), QStringLiteral("type")}, used);
    if (!genreKey.isEmpty()) {
        config.fields.insert(QStringLiteral("genre"), genreKey);
        used.insert(genreKey);
    }

    const QString descKey =
        pickKey(samples, {QStringLiteral("vod_content"), QStringLiteral("content"),
                          QStringLiteral("intro"), QStringLiteral("desc"),
                          QStringLiteral("description"), QStringLiteral("summary")}, used);
    if (!descKey.isEmpty())
        config.fields.insert(QStringLiteral("description"), descKey);

    const QString webKey =
        pickKey(samples, {QStringLiteral("detail"), QStringLiteral("weburl"),
                          QStringLiteral("web_url"), QStringLiteral("pageurl"),
                          QStringLiteral("page_url"), QStringLiteral("permalink"),
                          QStringLiteral("file_page_url"), QStringLiteral("link")}, used);
    if (!webKey.isEmpty())
        config.fields.insert(QStringLiteral("webUrl"), webKey);

    return config;
}

} // namespace

namespace SourceProbe {

QStringList defaultPaths(MediaType mediaType)
{
    // 路径表已外置到 probe-rules.json（videoPaths / musicPaths）。条数会随站点环境变，
    // 所以预算不写死 24/32/40 秒，而是按候选条数算（见 budgetMs）。
    // 影视沿用苹果 CMS 的 ac/wd 组合；音乐只保留“能按关键词搜、又能拿到 http(s) 直链”
    // 的曲目接口（iTunes/Audius/ccMixter/Subsonic/Jellyfin 等）。
    // 所有模板都必须带 {keyword}，否则“能列目录”的接口会被误判成可搜索源。
    return mediaType == MediaType::Video ? ProbeWords::videoPaths() : ProbeWords::musicPaths();
}

/// 影视站判定：词表已外置到 probe-rules.json，面板里可启停、可增删。
/// 正文命中任一“影视站特征词”（苹果 CMS、海洋 CMS、飞飞 CMS、PHPVOD 的署名），
/// 或正文/URL 路径命中任一“影视路径特征词”（vod 路由、ac=detail、m3u8 等）即认作影视站。
/// 弱词（m3u8）单独命中不算：宣传视频、产品演示页里同样有 m3u8，
/// 必须再有一条 vod 路由或 CMS 署名，两组弱词凑够两个也算。
/// 空正文早退保留：没有正文时只能靠后续路径试探，不该在这里下结论。
bool hasVideoSiteSignals(const QString &html, const QUrl &url)
{
    if (html.trimmed().isEmpty())
        return false;
    const QString lower = html.toLower();
    const QString path = url.path().toLower();
    return wordListHits(ProbeWords::groupEntries(ProbeWords::Group::VideoHomeWord), lower, QString())
           || wordListHits(ProbeWords::groupEntries(ProbeWords::Group::VideoPathWord), lower, path);
}

/// 首页是不是“应用下载页/推广壳”：这类页面是语料里 658 个无关域名的主体，
/// 让它们跑完 20 条候选路径纯属浪费预算。判定要求同时满足：
/// 没有任何音视频痕迹（audio/video 标签、m3u8/mp3 后缀）、没有 vod 路由、
/// 并且至少出现两个“下载 App”类按钮文案。
bool looksLikeDownloadShell(const QString &html, const QUrl &url)
{
    if (html.trimmed().isEmpty())
        return false;
    const QString lower = html.toLower();
    const QString path = url.path().toLower();
    if (lower.contains(QLatin1String("<audio")) || lower.contains(QLatin1String("<video"))
        || lower.contains(QLatin1String(".m3u8")) || lower.contains(QLatin1String(".mp3"))
        || lower.contains(QLatin1String("vodsearch")) || lower.contains(QLatin1String("/index.php/vod/"))
        || lower.contains(QLatin1String("ac=detail")) || path.contains(QLatin1String("vod"))) {
        return false;
    }
    // 推广词改由探测词典（downloadShellWords 段）提供：应用壳文案变化时在
    // 面板里增删即可，不必改代码重编译；词典被清空时退回最小集合。
    QStringList markers = ProbeWords::downloadShellWords();
    if (markers.isEmpty())
        markers = {QStringLiteral("下载app"), QStringLiteral(".apk"),
                   QStringLiteral("应用宝")};
    int hits = 0;
    for (const QString &marker : markers) {
        if (lower.contains(marker))
            ++hits;
    }
    // 小页面（<60 KB）+ 两个标记就够；大页面要三个，避免资讯站长文里夹一句“下载 App”。
    return hits >= 3 || (hits >= 2 && html.size() < 60 * 1024);
}

namespace {

/// 首页搜索框的常见参数名。只认这些，避免把翻页/分类表单当成搜索入口。
/// 词表来自探测词典（keywordFields 段），用户可以在面板里追加本地站点的参数名。
bool isKeywordFieldName(const QString &name)
{
    return ProbeWords::keywordFields().contains(name.trimmed().toLower());
}

/// 取标签上的属性值，单双引号都认。
QString attribute(const QString &tag, const QString &name)
{
    const QRegularExpression re(
        QStringLiteral("%1\\s*=\\s*[\"']?([^\"'>\\s]+)").arg(name),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = re.match(tag);
    return match.hasMatch() ? match.captured(1).trimmed() : QString();
}

/// 拼接查询串：值里保留字面 {keyword}。不能用 QUrlQuery 重建，
/// 因为它会把花括号百分号编码成 %7Bkeyword%7D，下游替换占位符就失效了。
QString joinQueryPairs(const QList<QPair<QString, QString>> &pairs)
{
    QStringList parts;
    parts.reserve(pairs.size());
    for (const auto &pair : pairs) {
        parts.append(QString::fromUtf8(QUrl::toPercentEncoding(pair.first)) + QLatin1Char('=')
                     + pair.second);
    }
    return parts.join(QLatin1Char('&'));
}

/// 从 form 里的 input 反推搜索地址模板：关键词框换成 {keyword}，hidden 原样保留。
/// allowPost=true 时 POST 表单也按同一套规则拼成等价的 GET 模板：国内音乐站的
/// search.php 普遍同时接受 GET，先试一次 GET 比直接放弃覆盖得多。
QString templateFromForm(const QString &formTag, const QString &formBody, const QUrl &base,
                         bool allowPost)
{
    const QString method = attribute(formTag, QStringLiteral("method")).toLower();
    if (method == QLatin1String("post") && !allowPost)
        return QString();
    QString action = attribute(formTag, QStringLiteral("action"));
    if (action.isEmpty())
        action = base.toString();
    const QUrl url = base.resolved(QUrl(action));
    if (!url.isValid() || url.host().isEmpty())
        return QString();
    if (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https"))
        return QString();

    QList<QPair<QString, QString>> pairs;
    const QUrlQuery existing(url);
    for (const auto &item : existing.queryItems())
        pairs.append({item.first, QString::fromUtf8(QUrl::toPercentEncoding(item.second))});
    bool hasKeywordField = false;
    const QRegularExpression inputRe(QStringLiteral("(?is)<input\\b[^>]*>"));
    QRegularExpressionMatchIterator it = inputRe.globalMatch(formBody);
    while (it.hasNext()) {
        const QString tag = it.next().captured(0);
        const QString type = attribute(tag, QStringLiteral("type")).toLower();
        if (type == QLatin1String("submit") || type == QLatin1String("button")
            || type == QLatin1String("reset") || type == QLatin1String("image"))
            continue;
        const QString name = attribute(tag, QStringLiteral("name"));
        if (name.isEmpty())
            continue;
        if (isKeywordFieldName(name)) {
            pairs.append({name, QStringLiteral("{keyword}")});
            hasKeywordField = true;
        } else {
            pairs.append({name, QString::fromUtf8(
                                    QUrl::toPercentEncoding(attribute(tag,
                                                                      QStringLiteral("value"))))});
        }
    }
    if (!hasKeywordField || pairs.isEmpty())
        return QString();
    QUrl bare = url;
    bare.setQuery(QString());
    bare.setFragment(QString());
    return bare.toString(QUrl::FullyEncoded) + QLatin1Char('?') + joinQueryPairs(pairs);
}

/// 首页是否像音乐站：强词命中一个就成立；弱词（music/mp3/audio 这类英语站名）
/// 要凑够两个不同词，避免把带一句 “listen to music” 的资讯页/宣传页判成音乐站。
/// 词表来自探测词典（musicHomeWords 段），用户可以在面板里补自己遇到的站。
bool looksLikeMusicHome(const QString &lower)
{
    return wordListHits(ProbeWords::groupEntries(ProbeWords::Group::HomeWord), lower, QString());
}

/// 首页导航里的“搜索”页地址：路径像 search/so/find，且不带查询参数。
/// 只跟“裸”搜索页——带 ?wd= 的地址已经被“现成搜索链接”那一步处理过了。
QStringList searchPageCandidates(const QString &html, const QUrl &baseUrl)
{
    static const QRegularExpression anchorRe(
        QStringLiteral("(?is)<a\\s[^>]*href\\s*=\\s*[\"']([^\"']+)[\"']"));
    static const QRegularExpression searchPath(
        QStringLiteral("(^|/)(search|so|ss|searchresult|find|query|sousuo)(\\.php|\\.html)?(/|$)"),
        QRegularExpression::CaseInsensitiveOption);
    QStringList out;
    QSet<QString> seen;
    QRegularExpressionMatchIterator it = anchorRe.globalMatch(html);
    while (it.hasNext() && out.size() < 2) {
        const QString href = it.next().captured(1).trimmed();
        if (href.isEmpty())
            continue;
        const QUrl url = baseUrl.resolved(QUrl(href));
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https"))
            continue;
        if (url.hasQuery() || url.hasFragment())
            continue;
        if (!searchPath.match(url.path()).hasMatch())
            continue;
        const QString key = url.toString();
        if (seen.contains(key))
            continue;
        seen.insert(key);
        out.append(key);
    }
    return out;
}

/// 首页里的同域 JS bundle：SPA 音乐站的搜索框由脚本渲染，首页 HTML 里
/// 既没有表单也没有“搜索”链接，但接口路径常常写死在 bundle 里。
QStringList scriptCandidates(const QString &html, const QUrl &baseUrl)
{
    static const QRegularExpression scriptRe(
        QStringLiteral("(?is)<script[^>]+src\\s*=\\s*[\"']([^\"']+)[\"']"));
    QStringList out;
    QRegularExpressionMatchIterator it = scriptRe.globalMatch(html);
    while (it.hasNext() && out.size() < 2) {
        const QString src = it.next().captured(1).trimmed();
        if (src.isEmpty() || src.startsWith(QLatin1String("data:")))
            continue;
        const QUrl url = baseUrl.resolved(QUrl(src));
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (url.host().compare(baseUrl.host(), Qt::CaseInsensitive) != 0)
            continue;
        const QString path = url.path().toLower();
        if (!path.endsWith(QLatin1String(".js")))
            continue;
        // 第三方库（jquery/vendor/bootstrap）里不会有站点自己的搜索路径。
        if (path.contains(QLatin1String("jquery")) || path.contains(QLatin1String("vendor"))
            || path.contains(QLatin1String("bootstrap")) || path.contains(QLatin1String("polyfill")))
            continue;
        const QString key = url.toString();
        if (!out.contains(key))
            out.append(key);
    }
    return out;
}

/// 从 JS 文本里猜搜索模板：只认带 search/sousuo 的短路径。
/// 猜错只会多一次失败的试搜，不会落成坏源——最终仍以试搜验证为准。
QStringList searchTemplatesInScript(const QString &js, const QUrl &jsUrl)
{
    static const QRegularExpression quoted(
        QStringLiteral("[\"']([^\"'\\s<>]{4,160})[\"']"));
    static const QStringList keywordParams = {
        QStringLiteral("keyword="), QStringLiteral("key="), QStringLiteral("wd="),
        QStringLiteral("kw="),     QStringLiteral("q="),   QStringLiteral("word="),
        QStringLiteral("searchword="), QStringLiteral("name="),
    };
    QStringList out;
    QRegularExpressionMatchIterator it = quoted.globalMatch(js);
    while (it.hasNext() && out.size() < 2) {
        QString raw = it.next().captured(1).trimmed();
        const QString lower = raw.toLower();
        if (!(lower.contains(QLatin1String("search")) || lower.contains(QLatin1String("sousuo"))
              || lower.contains(QLatin1String("/ss"))))
            continue;
        if (lower.endsWith(QLatin1String(".js")) || lower.endsWith(QLatin1String(".css"))
            || lower.endsWith(QLatin1String(".png")) || lower.endsWith(QLatin1String(".jpg"))
            || lower.endsWith(QLatin1String(".gif")) || lower.endsWith(QLatin1String(".svg")))
            continue;
        if (lower.contains(QLatin1String("${")) || raw.contains(QLatin1Char(' ')))
            continue;
        bool replaced = false;
        for (const QString &param : keywordParams) {
            const int at = lower.indexOf(param);
            if (at < 0)
                continue;
            // 值可能是空串（`?keyword=`）：把参数名之后到下一个 & 的部分换成占位符。
            const int valueStart = at + param.size();
            int valueEnd = raw.indexOf(QLatin1Char('&'), valueStart);
            if (valueEnd < 0)
                valueEnd = raw.size();
            raw = raw.left(valueStart) + QStringLiteral("{keyword}") + raw.mid(valueEnd);
            replaced = true;
            break;
        }
        if (!replaced) {
            // 没有关键词参数：只对像“接口/页面”的路径补一个 keyword 参数。
            if (!(lower.contains(QLatin1String("/api/")) || lower.contains(QLatin1String("/ajax/"))
                  || lower.endsWith(QLatin1String(".php")) || lower.endsWith(QLatin1String(".html"))))
                continue;
            raw += raw.contains(QLatin1Char('?')) ? QStringLiteral("&keyword={keyword}")
                                                  : QStringLiteral("?keyword={keyword}");
        }
        // 手工拼回地址：QUrl 会把 {keyword} 转成 %7Bkeyword%7D，模板就失效了。
        QString pathPart = raw;
        QString queryPart;
        const int qm = pathPart.indexOf(QLatin1Char('?'));
        if (qm >= 0) {
            queryPart = pathPart.mid(qm + 1);
            pathPart = pathPart.left(qm);
        }
        const QUrl resolved = pathPart.startsWith(QLatin1String("http"))
                                  ? QUrl(pathPart)
                                  : jsUrl.resolved(QUrl(pathPart));
        if (!resolved.isValid() || resolved.host().isEmpty())
            continue;
        QString templateUrl = resolved.toString(QUrl::RemoveQuery | QUrl::RemoveFragment);
        if (!queryPart.isEmpty())
            templateUrl += QLatin1Char('?') + queryPart;
        if (!out.contains(templateUrl))
            out.append(templateUrl);
    }
    return out;
}

} // namespace

/// @brief 从首页 HTML 里发现搜索入口，产出含 {keyword} 的地址模板。
QStringList discoverSearchTemplates(const QString &html, const QUrl &baseUrl, bool musicHint)
{
    QStringList templates;
    if (html.trimmed().isEmpty() || !baseUrl.isValid())
        return templates;
    const QString lower = html.toLower();

    // 1) 表单：首页直接给出搜索框的站点最可靠，参数名、隐藏字段都能原样照抄。
    //    两轮扫描：GET 表单先收（能直接验证），POST 表单只作为“多数 PHP 站同时
    //    吃 GET”的补充排在后面，不占试搜的第一顺位。
    const QRegularExpression formRe(QStringLiteral("(?is)<form\\b[^>]*>"));
    for (int pass = 0; pass < 2; ++pass) {
        const bool allowPost = pass == 1;
        QRegularExpressionMatchIterator it = formRe.globalMatch(html);
        while (it.hasNext()) {
            const QRegularExpressionMatch match = it.next();
            const QString formTag = match.captured(0);
            const int bodyStart = match.capturedEnd(0);
            const int bodyEnd = html.indexOf(QStringLiteral("</form>"), bodyStart,
                                             Qt::CaseInsensitive);
            const QString body = html.mid(bodyStart, bodyEnd < 0 ? 0 : bodyEnd - bodyStart);
            if (body.isEmpty())
                continue;
            // 没有关键词框的表单（筛选、翻页）在这里被直接排掉。
            const QString tpl = templateFromForm(formTag, body, baseUrl, allowPost);
            if (!tpl.isEmpty() && !templates.contains(tpl))
                templates.append(tpl);
        }
    }

    // 2) 页面里现成的搜索链接：`?keyword=`、`?wd=` 这类地址被模板化。
    const QRegularExpression anchorRe(
        QStringLiteral("(?is)<a\\s[^>]*href\\s*=\\s*[\"']([^\"']+)[\"']"));
    QRegularExpressionMatchIterator anchorIt = anchorRe.globalMatch(html);
    QSet<QString> seenLinks;
    while (anchorIt.hasNext()) {
        const QString href = anchorIt.next().captured(1).trimmed();
        if (href.isEmpty() || !href.contains(QLatin1Char('?')) || !href.contains(QLatin1Char('=')))
            continue;
        const QUrl url = baseUrl.resolved(QUrl(href));
        if (!url.isValid() || url.host().isEmpty())
            continue;
        if (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https"))
            continue;
        const QUrlQuery source(url);
        QList<QPair<QString, QString>> pairs;
        bool hasKeywordField = false;
        for (const auto &item : source.queryItems()) {
            if (!hasKeywordField && isKeywordFieldName(item.first)) {
                pairs.append({item.first, QStringLiteral("{keyword}")});
                hasKeywordField = true;
            } else {
                pairs.append({item.first, QString::fromUtf8(
                                              QUrl::toPercentEncoding(item.second))});
            }
        }
        if (!hasKeywordField)
            continue;
        QUrl bare = url;
        bare.setQuery(QString());
        bare.setFragment(QString());
        const QString text = bare.toString(QUrl::FullyEncoded) + QLatin1Char('?')
                             + joinQueryPairs(pairs);
        if (!seenLinks.contains(text)) {
            seenLinks.insert(text);
            templates.append(text);
        }
    }

    // 3) 常见路径猜测：错误路径由试搜环节淘汰，不会落进用户源列表。
    //    触发条件不能只看“音乐/mp3”两个词——很多音乐站首页是榜单或播放器，
    //    标题写的是“听歌”“电台”“XX网”，所以词表放宽；用户明确选了音乐时
    //    （musicHint）不再看首页关键词，直接猜。
    QString origin = baseUrl.toString(QUrl::RemoveQuery | QUrl::RemovePath
                                      | QUrl::RemoveFragment);
    if (origin.endsWith(QLatin1Char('/')))
        origin.chop(1);
    auto appendGuesses = [&templates, &origin](const QStringList &guesses) {
        for (const QString &guess : guesses) {
            const QString text = origin + guess;
            if (!templates.contains(text))
                templates.append(text);
        }
    };
    if (musicHint || looksLikeMusicHome(lower)) {
        // 兜底猜测表同样外置（probe-rules.json 的 musicSearchGuesses）：这些是
        // “猜这个站可能把搜索页放在哪”，站长千奇百怪，外置后调整不用重新编译。
        appendGuesses(ProbeWords::musicSearchGuesses());
    }
    // 4) 影视站：首页没有表单也没有搜索链接时，先猜语料里验证过的入口。
    //    47/48 个可搜站的真实搜索页都是 /index.php/vod/search.html?wd=，
    //    盲试内置 6 条策略（每条都可能是 404）等于白打 5 次请求。
    if (!musicHint && hasVideoSiteSignals(html, baseUrl))
        appendGuesses(ProbeWords::videoSearchGuesses());
    return templates;
}

/// @brief 构造探查器，探查过程复用调用方的 HTTP 客户端。
Prober::Prober(HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_http(http)
{
}

/// @brief 释放探查器并中止在途请求。
Prober::~Prober()
{
    m_finished = true;
    if (m_activeReply != nullptr)
        m_activeReply->abort();
    if (m_validator != nullptr) {
        m_validator->abort();
        m_validator->deleteLater();
        m_validator = nullptr;
    }
}

/// @brief 开始探查指定站点。
/// @param site 站点入口。
/// @param hintType 期望的媒体类型（未知时由探查结果推断）。
/// @param extraPaths 额外的候选路径。
/// @note 全程受请求预算约束，超预算按失败收尾，避免单站点拖死界面。
void Prober::start(const QUrl &site, MediaType hintType, const QStringList &extraPaths,
                   bool autoDetect)
{
    // 新的一轮探测必须换一个代次：上一轮首页请求可能还在路上，
    // 不能让它复用同一个 Prober 时把迟到响应写进本轮结果。
    ++m_runGeneration;
    // 候选请求和试搜校验器也要立刻停掉。只靠代次过滤的话，旧请求仍会
    // 占着连接和预算继续跑；先 abort 再清空句柄，旧回调会因代次不符直接返回。
    if (m_activeReply != nullptr) {
        m_activeReply->abort();
        m_activeReply = nullptr;
    }
    if (m_validator != nullptr) {
        ConfigSearchProvider *oldValidator = m_validator;
        m_validator = nullptr;
        oldValidator->abort();
        oldValidator->deleteLater();
    }
    if (m_webValidator != nullptr) {
        // 网页型校验器同样先摘成员再 abort，避免 abort 同步发出的 finished
        // 被新一轮的状态接住。
        MaccmsWebProvider *oldWebValidator = m_webValidator;
        m_webValidator = nullptr;
        oldWebValidator->abort();
        oldWebValidator->deleteLater();
    }
    if (m_musicWebValidator != nullptr) {
        MusicWebProvider *oldMusicValidator = m_musicWebValidator;
        m_musicWebValidator = nullptr;
        oldMusicValidator->abort();
        oldMusicValidator->deleteLater();
    }
    m_finished = false;
    m_type = hintType;
    m_auto = autoDetect;
    m_extraPaths = extraPaths;
    m_result = Result();
    m_result.mediaType = hintType;
    m_result.hintType = hintType;
    m_candidateIndex = 0;
    m_candidates.clear();
    m_candidateTypes.clear();
    m_siteName.clear();
    m_inputPath.clear();
    m_homeApiHints.clear();
    // 重定向域名是上一站的兜底地址；复用同一个 Prober 时必须清空，
    // 否则会把上一站的接口再拼到新站上试一遍。
    m_redirectOrigin = QUrl();
    m_webFallbackPossible = false;
    m_webFallbackTried = false;
    m_musicWebTemplates.clear();
    m_musicWebPossible = false;
    m_musicWebTried = false;
    m_musicWebTemplateIndex = 0;
    m_musicWebKeywordIndex = 0;
    m_musicWebValidationCount = 0;
    m_musicWebJsCandidates.clear();
    m_musicWebJsIndex = 0;
    m_musicWebJsPending = false;
    ++m_musicWebJsToken; // 作废上一轮还在途的 JS 线索回调
    // 导航搜索页的跟进状态同样要清空：复用同一个 Prober 时，上一站的
    // “在途”标记会让本轮误以为还有一次机会，白等 6 秒。
    m_musicWebNavPending = false;
    m_musicWebDeferred = false;
    m_musicWebNavIndex = 0;
    m_musicWebNavCandidates.clear();
    ++m_musicWebNavToken; // 作废上一轮还在途的导航页回调
    m_validationFirstItems.clear();
    m_validationPasses = 0;
    m_validationNote.clear();
    // 失败归类计数必须每次探测清零，否则同一个 Prober 复用会把上一站的失败累积过来
    m_homeOk = false;
    m_shellPage = false;
    m_coreCandidateCount = 0;
    m_tableCandidateCount = 0;
    m_connFail = 0;
    m_denied = 0;
    m_unauthorized = 0;
    m_authRequired = 0;
    m_notFound = 0;
    m_notJson = 0;
    m_xml = 0;
    m_jsonNoItems = 0;
    m_jsonNoFields = 0;
    // 预算按候选条数算（见 budgetMs），这里先把可预知的路径条数记下来：
    // 首页请求还没回来，路径表已经是确定的。
    m_pathCount = defaultPaths(m_type).size()
                  + m_extraPaths.size()
                  + (m_auto ? defaultPaths(m_type == MediaType::Music ? MediaType::Video
                                                                    : MediaType::Music).size()
                            : 0);
    m_clock.start();

    m_site = site;
    if (!NetworkAddressPolicy::isHttpMediaUrl(m_site)) {
        fail(tr("网址无效，必须以 http:// 或 https:// 开头"));
        return;
    }
    if (m_site.path().isEmpty())
        m_site.setPath(QStringLiteral("/"));
    m_inputPath = m_site.path();
    m_origin = originOf(m_site);
    fetchHome();
}

/// @brief 取消探查并释放在途请求。
void Prober::cancel()
{
    // 让首页回调的代次立即失效；首页请求无法在这里单独 abort（HttpClient
    // 由多个源共享），但迟到回调只做 deleteLater，不再访问本对象。
    ++m_runGeneration;
    m_finished = true;
    if (m_activeReply != nullptr)
        m_activeReply->abort();
    // 候选校验用的 ConfigSearchProvider 是独立对象，cancel() 不能只停
    // 当前探测请求；必须同时 abort 它，否则旧 validator 会继续跑到超时，
    // 还可能在取消后回调到已经复用的 Prober。
    if (m_validator != nullptr) {
        m_validator->abort();
        m_validator->deleteLater();
        m_validator = nullptr;
    }
    if (m_webValidator != nullptr) {
        m_webValidator->abort();
        m_webValidator->deleteLater();
        m_webValidator = nullptr;
    }
}

/// @brief 本轮探测的总预算：按候选条数算，而不是写死 24/32/40 秒。
/// 路径表外置之后条数会随站点环境变；写死预算等于“后加的路径没机会被试”。
int Prober::budgetMs() const
{
    // 时间按“有效候选”分档：用户给的地址、首页线索、用户自定义路径都是高价值候选，
    // 每条留一次完整请求额度；内置路径表是盲试合集，半额即可——真正打不中的 6 条
    // 旧路径不该跟有效候选抢同样的时间。
    // 首页还没回来时只能按路径表估算（等同旧口径）；候选组装完就改用分档计数。
    const int coreCount = m_coreCandidateCount > 0 ? m_coreCandidateCount : m_pathCount;
    const int tableCount = m_tableCandidateCount;
    int core = kProbeBaseMs + coreCount * kCandidateAllowanceMs
               + tableCount * (kCandidateAllowanceMs / 2);
    // 旧标定值当下限：候选少时不会比原来更小气。
    const int floorMs = m_auto ? kBudgetFloorAuto
                               : (m_type == MediaType::Music ? kBudgetFloorMusic
                                                             : kBudgetFloorVideo);
    core = qMin(qMax(core, floorMs), kProbeBudgetCeiling);
    // 网页型兜底在候选阶段之后跑，它那一段时间必须从预算里单独留出来。
    return core + reserveMs();
}

/// @brief 给网页型音乐源预留的试搜时间；没有这一步要做就不预留。
int Prober::reserveMs() const
{
    if (m_musicWebPossible && !m_musicWebTried)
        return kMusicWebValidationTimeoutMs;
    return 0;
}

/// @brief 是否还有剩余请求预算。
bool Prober::budgetLeft() const
{
    return m_clock.elapsed() < budgetMs();
}

/// @brief 候选阶段还能用的预算（已扣掉网页源的预留时间）。
int Prober::candidateBudgetLeftMs() const
{
    return budgetMs() - reserveMs() - int(m_clock.elapsed());
}

/// @brief 记录一次候选请求结果，供最终失败诊断使用。
void Prober::recordAttempt(const QString &url, int status, const QString &note)
{
    Attempt attempt;
    attempt.url = url;
    attempt.status = status;
    attempt.note = note;
    m_result.attempts.append(attempt);
    MVP_LOG_INFO(lcProbe) << "试探" << status << note
                    << HttpClient::redactUrl(QUrl(url));
}

/// @brief 抓取首页并从链接/脚本中收集候选搜索入口。
void Prober::fetchHome()
{
    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), m_origin.toString() + QLatin1Char('/'));

    // 首页请求的完成回调可能晚于 Prober/探测对话框的析构；这里用 QPointer
    // 作为生命周期护栏，并带上本轮代次，迟到响应只释放 reply，不再碰本对象。
    const int generation = m_runGeneration;
    QPointer<Prober> self(this);
    // 首页只用来拿站点标题和真实域名，打不开也照样去试接口
    m_http->fetch(m_site, QByteArray(), headers, [this, self, generation](QNetworkReply *reply) {
        if (self.isNull()) {
            if (reply != nullptr)
                reply->deleteLater();
            return;
        }
        if (m_finished || generation != m_runGeneration) {
            if (reply != nullptr)
                reply->deleteLater();
            return;
        }
        QString homeHtml;
        if (reply != nullptr) {
            const int status =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QUrl finalUrl = reply->url();
            // 首页跳转只作为“备用地址”：很多站点首页会跳到营销站（itunes.apple.com
            // 就跳到 www.apple.com），接口其实还在用户输入的那个域名上。
            if (finalUrl.isValid() && !finalUrl.host().isEmpty()) {
                m_site = finalUrl;
                m_redirectOrigin = originOf(finalUrl);
            }
            bool tooLarge = false;
            const QByteArray raw =
                HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes, &tooLarge);
            if (HttpClient::isHttpSuccess(reply) && !tooLarge) {
                m_homeOk = true;
                homeHtml = HtmlEncoding::decode(raw);
                const QString html = homeHtml;
                const QRegularExpression titleRe(QStringLiteral("(?is)<title[^>]*>(.*?)</title>"));
                const QRegularExpressionMatch match = titleRe.match(html);
                if (match.hasMatch()) {
                    m_siteName = match.captured(1).simplified();
                    m_siteName.remove(QRegularExpression(QStringLiteral("<[^>]*>")));
                }
                // 首页直接写出的接口路径优先于盲试内置路径；
                // 这是覆盖 /inc/api.php、/from/xxx/、非标准端口的关键。
                m_homeApiHints = extractHomeApiHints(html);
                if (m_type == MediaType::Video || m_auto)
                    m_webFallbackPossible = hasVideoSiteSignals(html, m_site);
                // 音乐侧：从首页表单/搜索链接推出搜索入口。推到模板才有
                // “首页 → 可搜”的可能；推不出来就不占用一次网页型试搜。
                if (m_type == MediaType::Music || m_auto) {
                    m_musicWebTemplates =
                        discoverSearchTemplates(html, m_site, m_type == MediaType::Music);
                    m_musicWebPossible = !m_musicWebTemplates.isEmpty();
                    // 首页没有静态搜索入口（搜索框由 JS 渲染，或只放在二级页）时，
                    // 跟一个导航里的“搜索”页再找一次表单，别直接判成不可搜。
                    if (m_musicWebTemplates.isEmpty()) {
                        m_musicWebNavCandidates = searchPageCandidates(html, m_site);
                        if (!m_musicWebNavCandidates.isEmpty()) {
                            m_musicWebPossible = true; // 还有一次机会，先别判死
                            m_musicWebNavIndex = 0;
                            fetchSearchPageHint(QUrl(m_musicWebNavCandidates.at(0)));
                        } else {
                            // 导航里也没有“搜索”链接：搜索框可能是 JS 渲染的，
                            // 扫一眼同域 bundle 里写死的搜索路径。
                            m_musicWebJsCandidates = scriptCandidates(html, m_site);
                            if (!m_musicWebJsCandidates.isEmpty()) {
                                m_musicWebPossible = true;
                                m_musicWebJsIndex = 0;
                                fetchJsHint(QUrl(m_musicWebJsCandidates.at(0)));
                            }
                        }
                    }
                }
            } else {
                // 首页失败也要归类，否则用户只看到一句笼统的“没有找到接口”
                if (status == 0)
                    ++m_connFail;
                else if (status == 401 || status == 403)
                    ++m_denied;
                else if (status == 404)
                    ++m_notFound;
                recordAttempt(m_site.toString(), status, tr("首页打不开"));
            }
            reply->deleteLater();
        }

        // 应用下载页/推广壳早退：没有任何接口线索、也没有可搜的网页入口，
        // 再跑 20 条候选路径只是把预算烧在一个不存在的接口上。
        // 语料 725 个域名里有 658 个属这一类，早退能省下整轮探测时间。
        if (!homeHtml.isEmpty() && m_homeApiHints.isEmpty() && !m_webFallbackPossible
            && !m_musicWebPossible && looksLikeDownloadShell(homeHtml, m_site)) {
            m_shellPage = true;
            recordAttempt(m_site.toString(), 0,
                          tr("首页判定为应用下载页/推广壳，未再试探接口路径"));
            fail(diagnoseFailure());
            return;
        }

        // 候选路径：用户明确给的接口 > 首页里抓到的接口 > 用户自定义路径 > 内置路径。
        // 首页线索里 /at/xml/ 不能解析，必须排在 JSON 线索之后，
        // 否则真实站点会先浪费一次请求（apibdzy 首页同时暴露 xml 和 json）。
        QStringList jsonHints;
        QStringList xmlHints;
        for (const QString &hint : m_homeApiHints) {
            if (hint.contains(QLatin1String("/at/xml"), Qt::CaseInsensitive))
                xmlHints.append(hint);
            else
                jsonHints.append(hint);
        }
        m_homeApiHints = jsonHints + xmlHints;
        const QString userPath = m_inputPath;
        const MediaType otherType =
            m_type == MediaType::Video ? MediaType::Music : MediaType::Video;
        QStringList samePaths;
        QStringList otherPaths;
        QVector<MediaType> sameTypes;
        QVector<MediaType> otherTypes;
        QSet<QString> seenPaths;
        /// 内置路径表进来的模板：预算只给半额（它们是盲试合集，不是用户给的地址）。
        QSet<QString> tableTemplates;
        auto addPath = [&](QString path, MediaType type, bool other) {
            path = appendProbeQuery(path, type);
            if (path.isEmpty() || !path.contains(QLatin1String("{keyword}")))
                return false; // 没有关键词占位符的地址不能当搜索源
            if (seenPaths.contains(path))
                return false;
            seenPaths.insert(path);
            if (other) {
                otherPaths.append(path);
                otherTypes.append(type);
            } else {
                samePaths.append(path);
                sameTypes.append(type);
            }
            return true;
        };

        if (userPath.size() > 1 && looksLikeApiPath(userPath))
            addPath(userPath, m_type, false);

        for (const QString &hint : m_homeApiHints)
            addPath(hint, m_type, false);

        for (const QString &extra : m_extraPaths) {
            const QString trimmed = extra.trimmed();
            if (trimmed.isEmpty())
                continue;
            if (trimmed.startsWith(QLatin1String("http")))
                addPath(trimmed, m_type, false);
            else
                addPath(trimmed.startsWith(QLatin1Char('/')) ? trimmed
                                                             : QLatin1Char('/') + trimmed,
                        m_type, false);
        }

        for (const QString &path : defaultPaths(m_type)) {
            if (addPath(path, m_type, false))
                tableTemplates.insert(samePaths.last());
        }
        if (m_auto) {
            for (const QString &path : defaultPaths(otherType)) {
                if (addPath(path, otherType, true))
                    tableTemplates.insert(otherPaths.last());
            }
        }

        m_candidates.clear();
        m_candidateTypes.clear();
        m_coreCandidateCount = 0;
        m_tableCandidateCount = 0;
        QSet<QString> seenCandidates;
        /// 返回是否真的新增：去重掉的候选不占预算，也不该算进“有效候选数”。
        auto appendCandidate = [&](const QString &url, MediaType type) {
            if (seenCandidates.contains(url))
                return false;
            seenCandidates.insert(url);
            m_candidates.append(url);
            m_candidateTypes.append(type);
            return true;
        };

        // 完整 URL 只试一次；相对路径先走用户输入的域名，再走首页跳转域名。
        // 先试当前类型的全部候选，再决定是否转网页型，最后才试另一种类型。
        // 否则影视网页站会把 16 次音乐路径都浪费掉，甚至在 20 次上限前触不到
        // 网页型 fallback。
        const bool hasRedirect = m_redirectOrigin.isValid() && !m_redirectOrigin.host().isEmpty()
                              && m_redirectOrigin != m_origin;
        const QVector<QUrl> origins = hasRedirect ? QVector<QUrl>{m_origin, m_redirectOrigin}
                                                  : QVector<QUrl>{m_origin};
        auto appendForOrigin = [&](const QStringList &paths,
                                   const QVector<MediaType> &types,
                                   const QUrl &origin) {
            for (int i = 0; i < paths.size(); ++i) {
                const QString path = paths.at(i);
                const bool table = tableTemplates.contains(path);
                if (path.startsWith(QLatin1String("http"), Qt::CaseInsensitive)) {
                    if (appendCandidate(path, types.value(i, m_type))) {
                        if (table)
                            ++m_tableCandidateCount;
                        else
                            ++m_coreCandidateCount;
                    }
                    continue;
                }
                const QString relative = path.startsWith(QLatin1Char('/'))
                                             ? path
                                             : QLatin1Char('/') + path;
                if (appendCandidate(origin.toString() + relative, types.value(i, m_type))) {
                    if (table)
                        ++m_tableCandidateCount;
                    else
                        ++m_coreCandidateCount;
                }
            }
        };

        for (const QUrl &origin : origins)
            appendForOrigin(samePaths, sameTypes, origin);

        // 同类型 JSON 候选都失败后再给网页型影视一次机会；标记不是真实 URL。
        if (m_webFallbackPossible
            && appendCandidate(QString::fromLatin1(kWebFallbackMarker), MediaType::Video))
            ++m_coreCandidateCount;

        if (m_auto) {
            for (const QUrl &origin : origins)
                appendForOrigin(otherPaths, otherTypes, origin);
        }

        // 首页线索与跳转域名会把候选翻倍，实际条数可能超过开始时的估算；
        // 预算按实际条数再抬一次，否则尾部候选会被时间截断。
        m_pathCount = qMax(m_pathCount, m_candidates.size());
        probeNextCandidate();
    }, NetLimits::kHtmlBytes, m_origin);
}

/// @brief 按顺序探查下一个候选入口，命中则进入试搜验证。
void Prober::probeNextCandidate()
{
    if (m_finished)
        return;
    const int baseAttempts = m_auto ? (defaultPaths(MediaType::Video).size()
                                      + defaultPaths(MediaType::Music).size())
                                    : defaultPaths(m_type).size();
    // 首页线索、用户自定义路径、用户直接粘贴的接口都是额外候选，
    // 不能占用内置路径的预算，否则最后几条默认路径会被截断。
    const int userPathBudget =
        (m_inputPath.size() > 1 && looksLikeApiPath(m_inputPath)) ? 1 : 0;
    // 候选列表已经把“用户输入域名 + 首页跳转域名”两个 origin 展开过了；
    // 只按路径条数估算预算，有跳转时实际候选会翻倍，列表尾部会被截掉。
    // 预算取实际候选数与路径估算的较大值，总耗时仍由 budgetLeft() 控制。
    const int realCandidates = m_candidates.size();
    const int maxAttempts = qMax(
        realCandidates,
        baseAttempts + m_extraPaths.size() + m_homeApiHints.size() + userPathBudget);
    if (m_candidateIndex >= m_candidates.size() || m_candidateIndex >= maxAttempts) {
        // 候选末尾还没走到网页型标记时，也要给网页型一次机会。
        if (m_webFallbackPossible && !m_webFallbackTried) {
            tryWebFallback();
            return;
        }
        // 音乐站没有“苹果 CMS”那样的公共接口，最后一步是网页型音乐源。
        if (m_musicWebPossible && !m_musicWebTried) {
            tryMusicWebFallback();
            return;
        }
        fail(diagnoseFailure());
        return;
    }
    // 候选阶段不能把预算吃干净：网页型音乐源（最后一个兜底）需要 12 秒试搜，
    // 用 budgetLeft() 判断的话，站点往往在这里就“超时失败”，首页入口根本没跑。
    if (candidateBudgetLeftMs() <= 0) {
        if (m_webFallbackPossible && !m_webFallbackTried) {
            tryWebFallback();
            return;
        }
        if (m_musicWebPossible && !m_musicWebTried) {
            tryMusicWebFallback();
            return;
        }
        fail(tr("探测超时：%1 个候选里没有一个在时限内返回").arg(m_candidateIndex));
        return;
    }

    const int candidateIndex = m_candidateIndex++;
    const QString tpl = m_candidates.at(candidateIndex);
    if (tpl == QString::fromLatin1(kWebFallbackMarker)) {
        tryWebFallback();
        return;
    }
    // 每个候选分到的时间：候选条数来自路径表（影视 10 / 音乐 11，首页线索与用户路径另算），
    // 固定 6 秒一定超出预算，后面几条连一次机会都没有。按“剩余时间 / 剩余候选”均分，
    // 下限 2.5 秒（接口在局域网/普通宽带上多数 <1 秒就返回）。
    const int remainingCandidates = qMax(1, qMin(m_candidates.size(), maxAttempts) - candidateIndex);
    const int timeoutMs =
        qBound(kCandidateMinTimeoutMs, candidateBudgetLeftMs() / remainingCandidates,
               kRequestTimeoutMs);
    const MediaType candidateType = m_candidateTypes.value(candidateIndex, m_type);
    // 音乐真实验证用的是 love/jazz，而不是中文“音乐/歌曲”：
    // 国际音乐 API（iTunes/Audius/ccMixter）对英文基准词更稳定，
    // 中文曲库（网易云/QQ/酷狗）也普遍能返回 love 的结果。
    // 影视的第一关键词同样来自探测词典（validateKeywords 里 type=video 的第一条），
    // 用户换成新剧名就能试，不用改代码。
    const QString keyword = candidateType == MediaType::Video
                                ? videoWebKeywords().value(0, tr("电影"))
                                : QStringLiteral("love");
    const QString probeUrl = renderUrl(tpl, keyword, 10);

    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), m_origin.toString() + QLatin1Char('/'));

    QNetworkReply *reply =
        m_http->get(QUrl(probeUrl), QByteArray(), headers, NetLimits::kJsonBytes, m_origin);
    if (reply == nullptr) {
        recordAttempt(probeUrl, 0, tr("请求未发出"));
        probeNextCandidate();
        return;
    }
    m_activeReply = reply;

    // 超时定时器不能被地址复用误伤：旧 reply 释放后，新 reply 可能正好
    // 落在同一块堆地址上，若只比较裸指针就会把新一轮的请求 abort 掉。
    // 用 QPointer 跟住旧对象，并带上本轮代次，复用 Prober 后旧定时器直接失效。
    const int generation = m_runGeneration;
    QPointer<QNetworkReply> guard(reply);
    QTimer::singleShot(timeoutMs, this, [this, guard, generation] {
        if (generation != m_runGeneration || guard.isNull())
            return;
        if (m_activeReply == guard.data()) {
            m_activeReply = nullptr;
            guard->abort();
        }
    });

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, probeUrl, tpl, keyword, candidateType, generation] {
        // 复用 Prober 后，上一轮的候选响应不能继续写入新一轮的候选/结果计数。
        if (m_finished || generation != m_runGeneration) {
            reply->deleteLater();
            return;
        }
        if (m_activeReply == reply)
            m_activeReply = nullptr;

        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        bool tooLarge = false;
        const QByteArray payload =
            HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
        QJsonArray items;
        QString itemsPath;
        const ReplyClass replyClass =
            classifyReply(reply, probeUrl, status, payload, tooLarge, &items, &itemsPath);
        reply->deleteLater();
        if (replyClass != ReplyClass::Usable) {
            probeNextCandidate();
            return;
        }

        const QVector<FieldSample> samples = collectSamples(items);
        const QString titleKey =
            pickKey(samples, {QStringLiteral("vod_name"), QStringLiteral("trackname"),
                              QStringLiteral("track_name"), QStringLiteral("upload_name"),
                              QStringLiteral("songname"), QStringLiteral("song_name"),
                              QStringLiteral("song"), QStringLiteral("title"),
                              QStringLiteral("name")}, {}, true);
        const StreamPick stream = pickStream(samples, candidateType);

        // Subsonic/Navidrome 搜索结果只有歌曲 id，没有直链；
        // 这里生成 @https://host/rest/stream?id={id}&u=... 模板，
        // 由 ConfigMapper 在运行时把 {id} 换成实际歌曲 id。
        // 必须只对 searchResult*.song 生效：searchResult*.album 的 id 是专辑 id，
        // 拿来拼 /rest/stream 会得到一个不能播放的地址。
        QString subsonicIdKey;
        QString subsonicStreamSpec;
        if (stream.key.isEmpty() && candidateType == MediaType::Music
            && itemsPath.contains(QLatin1String("searchResult"), Qt::CaseInsensitive)
            && itemsPath.contains(QLatin1String("song"), Qt::CaseInsensitive)) {
            subsonicIdKey = pickKey(samples, {QStringLiteral("id"), QStringLiteral("songid")});
            const QString streamTemplate = restStreamTemplate(tpl);
            if (!subsonicIdKey.isEmpty() && !streamTemplate.isEmpty())
                subsonicStreamSpec = QStringLiteral("@") + streamTemplate;
        }

        if (titleKey.isEmpty() || (stream.key.isEmpty() && subsonicStreamSpec.isEmpty())) {
            ++m_jsonNoFields;
            recordAttempt(probeUrl, status,
                          titleKey.isEmpty() ? tr("没有标题字段") : tr("没有播放地址字段"));
            probeNextCandidate();
            return;
        }

        // 组装建议配置
        const MediaType detected = detectType(samples, stream, candidateType);
        const SourceConfig config =
            buildSuggestedConfig(tpl, samples, itemsPath, titleKey, stream,
                                 subsonicIdKey, subsonicStreamSpec, detected,
                                 m_origin, m_site, m_siteName);

        recordAttempt(probeUrl, status,
                      subsonicStreamSpec.isEmpty()
                          ? tr("接口可用，正在试搜校验")
                          : tr("接口可用，已把歌曲 id 映射为 /rest/stream，正在试搜校验"));
        validate(config, keyword);
    });
}

/// @brief 按 HTTP 状态与正文形态归类候选响应；失败时同步计数并记录尝试。
Prober::ReplyClass Prober::classifyReply(QNetworkReply *reply, const QString &probeUrl,
                                         int status, const QByteArray &payload,
                                         bool tooLarge, QJsonArray *items,
                                         QString *itemsPath)
{
    if (!HttpClient::isHttpSuccess(reply)) {
        if (status == 0)
            ++m_connFail;
        else if (status == 401 || status == 403)
            ++m_denied;
        else if (status == 404)
            ++m_notFound;
        const QString errorText = HttpClient::describeError(reply);
        recordAttempt(probeUrl, status, errorText.isEmpty() ? tr("HTTP 失败") : errorText);
        return ReplyClass::HttpFailure;
    }

    if (tooLarge) {
        // 超限只对 2xx 正文成立；404/500 的大错误页已在上面按 HTTP 状态
        // 记录，不能把真实的 404/403 覆盖成“响应过大”。
        recordAttempt(probeUrl, status, tr("响应超过 2 MB 上限"));
        return ReplyClass::TooLarge;
    }

    // 先按正文形态归类，避免把所有非 JSON 响应都笼统说成“返回网页”。
    const QString prefix = HtmlEncoding::decode(payload.left(512)).trimmed();
    const QString lowerPrefix = prefix.toLower();
    // 授权失败提示词由词典（unauthorizedHints 段）提供：各 CMS 说法不同，
    // 用户遇到新说法可在面板里补词，不必改代码；词典为空时退回最小集合。
    QStringList hints = ProbeWords::unauthorizedHints();
    if (hints.isEmpty())
        hints = {QStringLiteral("未授权"), QStringLiteral("已到期")};
    bool unauthorized = false;
    for (const QString &hint : hints) {
        if (lowerPrefix.contains(hint)) {
            unauthorized = true;
            break;
        }
    }
    if (unauthorized) {
        ++m_unauthorized;
        recordAttempt(probeUrl, status, tr("接口提示 IP 未授权/已到期"));
        return ReplyClass::Unauthorized;
    }
    const bool looksXml = lowerPrefix.startsWith(QLatin1String("<?xml"))
                       || lowerPrefix.startsWith(QLatin1String("<rss"))
                       || lowerPrefix.startsWith(QLatin1String("<list"))
                       || (lowerPrefix.startsWith(QLatin1Char('<'))
                           && !lowerPrefix.startsWith(QLatin1String("<html"))
                           && !lowerPrefix.startsWith(QLatin1String("<!doctype")));
    if (looksXml) {
        ++m_xml;
        recordAttempt(probeUrl, status, tr("返回 XML 接口（当前只解析 JSON）"));
        return ReplyClass::Xml;
    }

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        ++m_notJson;
        recordAttempt(probeUrl, status, tr("返回的不是 JSON"));
        return ReplyClass::NotJson;
    }

    const QJsonValue root =
        document.isArray() ? QJsonValue(document.array()) : QJsonValue(document.object());

    if (subsonicAuthFailure(root)) {
        ++m_authRequired;
        recordAttempt(probeUrl, status, tr("Subsonic/Navidrome 返回认证失败"));
        return ReplyClass::AuthRequired;
    }

    QJsonArray foundItems;
    QString foundPath;
    int itemsScore = -1;
    int nodeBudget = 4096;
    scanArrays(root, QString(), 0, &itemsScore, &foundItems, &foundPath, &nodeBudget);
    if (foundItems.isEmpty()) {
        ++m_jsonNoItems;
        recordAttempt(probeUrl, status, tr("JSON 里没有结果数组"));
        return ReplyClass::NoItems;
    }

    if (items != nullptr)
        *items = foundItems;
    if (itemsPath != nullptr)
        *itemsPath = foundPath;
    return ReplyClass::Usable;
}

/// @brief 用示例关键词试搜，确认生成的源能真正返回条目。
void Prober::validate(const SourceConfig &config, const QString &keyword)
{
    if (!config.urlTemplate.contains(QLatin1String("{keyword}"))) {
        recordAttempt(config.urlTemplate, 0, tr("接口地址不含关键词占位符，不能作为搜索源"));
        probeNextCandidate();
        return;
    }
    m_validationFirstItems.clear();
    startValidation(config, keyword, 1);
}

/// @brief 第 pass 轮验证：失败则按诊断结果调整字段后再试。
void Prober::startValidation(const SourceConfig &config, const QString &keyword, int pass)
{
    MVP_LOG_INFO(lcProbe) << "校验配置" << config.id << config.name << "第" << pass << "轮";

    ConfigSearchProvider *provider = new ConfigSearchProvider(config, m_http, this);
    m_validator = provider;
    // 捕获本次 provider 的 QPointer：回调里只能清理自己，不能把同一轮
    // 已经启动的新 validator 当成旧对象 deleteLater。
    QPointer<ConfigSearchProvider> guard(provider);
    connect(provider, &SearchProviderBase::finished, this,
            [this, config, pass, guard](const QString &sourceId, const QVector<MediaItem> &items,
                                        int filtered, const QString &error) {
                Q_UNUSED(sourceId)
                Q_UNUSED(filtered)
                if (m_finished || guard.isNull() || m_validator.data() != guard.data())
                    return;
                if (!guard.isNull())
                    guard->deleteLater();
                m_validator = nullptr;

                if (pass == 1) {
                    if (!error.isEmpty()) {
                        recordAttempt(config.urlTemplate, 0, tr("试搜失败：%1").arg(error));
                        probeNextCandidate();
                        return;
                    }
                    if (items.isEmpty()) {
                        recordAttempt(config.urlTemplate, 0, tr("试搜没有结果"));
                        probeNextCandidate();
                        return;
                    }
                    // 第一次用第二关键词搜到结果，再确认接口真的处理 wd：
                    // 很多站点的 ac=detail 会忽略 wd 并返回固定最新列表，只做一次
                    // 试搜会把这种“只能列目录”的接口误存成可搜索源。
                    m_validationFirstItems = items;
                    const QString secondKeyword =
                        config.mediaType == MediaType::Video
                            ? videoWebKeywords().value(1, tr("电视剧"))
                            : QStringLiteral("jazz");
                    startValidation(config, secondKeyword, 2);
                    return;
                }

                if (pass == 2) {
                    if (error.isEmpty() && !items.isEmpty()
                        && sameResultTitles(m_validationFirstItems, items)) {
                        recordAttempt(config.urlTemplate, 0,
                                      tr("接口忽略关键词，只返回固定列表，不能作为搜索源"));
                        m_validationFirstItems.clear();
                        probeNextCandidate();
                        return;
                    }
                    if (error.isEmpty() && items.isEmpty()) {
                        // 第二次恰好没有结果并不等于接口不能用：影视站的片库可能
                        // 没有这个词，音乐 API 也可能没有 jazz。再补一个高频词，
                        // 三轮都空才降级为“仅首轮命中”，并明确提示用户。
                        const QString thirdKeyword =
                            config.mediaType == MediaType::Video
                                ? videoWebKeywords().value(2, tr("庆余年"))
                                : QStringLiteral("hello");
                        startValidation(config, thirdKeyword, 3);
                        return;
                    }
                    if (!error.isEmpty()) {
                        m_validationPasses = 1;
                        m_validationNote = tr("第二关键词请求失败，按首轮结果接受");
                    } else {
                        m_validationPasses = 2;
                        m_validationNote = tr("两轮关键词校验通过");
                    }
                    acceptConfig(config, items.isEmpty() ? m_validationFirstItems : items);
                    return;
                }

                // 第三轮：有结果就再确认一次“不是固定列表”；仍为空则按首轮接受，
                // 但 validationPasses 保持 1，让界面知道只验证了一个关键词。
                if (error.isEmpty() && !items.isEmpty()
                    && sameResultTitles(m_validationFirstItems, items)) {
                    recordAttempt(config.urlTemplate, 0,
                                  tr("接口忽略关键词，只返回固定列表，不能作为搜索源"));
                    m_validationFirstItems.clear();
                    probeNextCandidate();
                    return;
                }
                if (error.isEmpty() && !items.isEmpty()) {
                    m_validationPasses = 3;
                    m_validationNote = tr("三轮关键词校验通过");
                    acceptConfig(config, items);
                    return;
                }
                m_validationPasses = 1;
                m_validationNote = tr("第三关键词仍无结果，仅首轮命中，建议手工确认");
                MVP_LOG_INFO(lcProbe) << config.id << "第三关键词没有命中，按首轮结果接受";
                acceptConfig(config, m_validationFirstItems);
            });
    provider->search(keyword, 10);
}

/// @brief 接口型探查全部失败时，回退尝试网页型影视源。
void Prober::tryWebFallback()
{
    if (m_finished || m_webFallbackTried)
        return;
    m_webFallbackTried = true;

    if (!m_webFallbackPossible || (!m_auto && m_type != MediaType::Video)) {
        probeNextCandidate();
        return;
    }

    QUrl origin = m_origin;
    if (!origin.isValid() || origin.host().isEmpty())
        origin = originOf(m_site);
    if (!origin.isValid() || origin.host().isEmpty()) {
        recordAttempt(m_site.toString(), 0, tr("网页型影视源没有可用站点域名"));
        probeNextCandidate();
        return;
    }

    SourceConfig config;
    QString hostPart = origin.host().toLower();
    hostPart.replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")), QStringLiteral("_"));
    if (hostPart.isEmpty())
        hostPart = QStringLiteral("site");
    const QString suffix = QString::fromLatin1(
        QCryptographicHash::hash(origin.toString().toUtf8(), QCryptographicHash::Sha1)
            .toHex()
            .left(6));
    config.id = QStringLiteral("web_") + hostPart + QLatin1Char('_') + suffix;
    config.name = m_siteName.isEmpty() ? origin.host() : m_siteName;
    if (!config.name.contains(QStringLiteral("网页")))
        config.name += tr("（网页源）");
    config.enabled = true;
    config.builtin = false; // 用户添加的网页源，允许删除
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = origin.toString() + QLatin1Char('/');
    config.headers.insert(QStringLiteral("Referer"), m_origin.toString() + QLatin1Char('/'));

    if (!config.isValid()) {
        recordAttempt(config.urlTemplate, 0, tr("网页型影视源配置不完整"));
        probeNextCandidate();
        return;
    }

    // 只验搜索页是否真的按关键词返回影片链接，不抓详情/播放页；
    // 完整播放链交给保存后的“测试”按钮，避免探测阶段长时间卡住。
    MaccmsWebProvider *provider = new MaccmsWebProvider(config, m_http, this);
    m_webValidator = provider;
    provider->setValidationMode(true);
    QPointer<MaccmsWebProvider> guard(provider);

    QTimer::singleShot(kWebValidationTimeoutMs, this, [this, guard] {
        if (m_finished || guard.isNull() || m_webValidator != guard)
            return;
        m_webValidator->abort();
        m_webValidator->deleteLater();
        m_webValidator = nullptr;
        recordAttempt(m_site.toString(), 0, tr("网页型影视试搜超时"));
        probeNextCandidate();
    });

    connect(provider, &SearchProviderBase::finished, this,
            [this, config, guard](const QString &sourceId, const QVector<MediaItem> &items,
                                  int filtered, const QString &error) {
                Q_UNUSED(sourceId)
                Q_UNUSED(filtered)
                if (m_finished)
                    return;
                if (m_webValidator != guard)
                    return;
                if (!guard.isNull())
                    guard->deleteLater();
                m_webValidator = nullptr;

                if (error.isEmpty() && !items.isEmpty()) {
                    acceptWebConfig(config, items);
                    return;
                }
                recordAttempt(config.urlTemplate, 0,
                              error.isEmpty() ? tr("网页型影视试搜没有结果")
                                              : tr("网页型影视试搜失败：%1").arg(error));
                probeNextCandidate();
            });

    // 试搜词来自探测词典（validateKeywords 里 type=video 的第一条），
    // 默认“电影”；用户换成当季剧名也能生效。
    provider->search(videoWebKeywords().value(0, tr("电影")), 3);
}

/// @brief 接受网页型源并携带试搜样本返回。
void Prober::acceptWebConfig(const SourceConfig &config, const QVector<MediaItem> &items)
{
    Result result = m_result;
    result.ok = true;
    result.siteKind = SiteKind::MaccmsWeb;
    result.mediaType = MediaType::Video;
    result.autoDetected = m_result.hintType != MediaType::Video;
    result.siteName = config.name;
    result.siteUrl = m_site;
    result.config = config;
    result.sampleCount = items.size();
    result.validationPasses = 1;
    result.validationNote = tr("网页型影视源试搜命中 %1 条").arg(items.size());
    const int take = qMin(items.size(), 5);
    for (int i = 0; i < take; ++i) {
        QString line = items.at(i).displayName();
        const QString meta = items.at(i).metaLine();
        if (!meta.isEmpty())
            line += QStringLiteral("  ·  ") + meta;
        result.sampleTitles.append(line);
    }
    done(result);
}

/// @brief 首页没有静态搜索入口时，抓导航里的搜索页再找一次表单。
void Prober::fetchSearchPageHint(const QUrl &pageUrl)
{
    if (m_finished || m_musicWebNavPending || !NetworkAddressPolicy::isHttpMediaUrl(pageUrl))
        return;
    m_musicWebNavPending = true;
    const int generation = m_runGeneration;
    const int token = ++m_musicWebNavToken;

    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), m_origin.toString() + QLatin1Char('/'));

    // 只是补一个表单，不能拖住整轮探测：6 秒没回来就按“没找到入口”继续。
    QTimer::singleShot(kMusicWebNavTimeoutMs, this, [this, generation, token] {
        if (m_finished || generation != m_runGeneration || token != m_musicWebNavToken)
            return;
        m_musicWebNavPending = false;
        if (m_musicWebDeferred) {
            m_musicWebDeferred = false;
            tryMusicWebFallback();
        }
    });

    QPointer<Prober> self(this);
    m_http->fetch(
        pageUrl, QByteArray(), headers,
        [self, generation, token, pageUrl](QNetworkReply *reply) {
            QByteArray raw;
            if (reply != nullptr) {
                if (!self.isNull() && token == self->m_musicWebNavToken)
                    raw = HttpClient::readAllLimited(reply, NetLimits::kHtmlBytes);
                reply->deleteLater();
            }
            if (self.isNull() || self->m_finished || generation != self->m_runGeneration)
                return;
            // 超时已经把这次跟进判掉了，迟到的响应不再改结论。
            if (token != self->m_musicWebNavToken)
                return;
            self->m_musicWebNavPending = false;
            if (!raw.isEmpty()) {
                const QString html = HtmlEncoding::decode(raw);
                const QStringList found = discoverSearchTemplates(html, pageUrl, true);
                for (const QString &tpl : found) {
                    if (!self->m_musicWebTemplates.contains(tpl))
                        self->m_musicWebTemplates.append(tpl);
                }
                self->m_musicWebPossible = !self->m_musicWebTemplates.isEmpty();
            }
            // 第一个导航页没给出表单时，还有第二个候选就再跟一次。
            if (self->m_musicWebTemplates.isEmpty()
                && self->m_musicWebNavIndex + 1 < self->m_musicWebNavCandidates.size()) {
                ++self->m_musicWebNavIndex;
                self->fetchSearchPageHint(
                    QUrl(self->m_musicWebNavCandidates.at(self->m_musicWebNavIndex)));
                return;
            }
            if (self->m_musicWebDeferred) {
                self->m_musicWebDeferred = false;
                self->tryMusicWebFallback();
            }
        },
        NetLimits::kHtmlBytes, m_origin);
}

/// @brief 跟一个同域 JS bundle，从里面找搜索接口路径；最多跟两个文件。
void Prober::fetchJsHint(const QUrl &jsUrl)
{
    if (m_finished || m_musicWebJsPending || !NetworkAddressPolicy::isHttpMediaUrl(jsUrl))
        return;
    m_musicWebJsPending = true;
    const int generation = m_runGeneration;
    const int token = ++m_musicWebJsToken;

    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), m_origin.toString() + QLatin1Char('/'));

    // 线索补充只是“最后再试一次”，6 秒没回来就按“没找到入口”继续。
    QTimer::singleShot(kMusicWebNavTimeoutMs, this, [this, generation, token] {
        if (m_finished || generation != m_runGeneration || token != m_musicWebJsToken)
            return;
        m_musicWebJsPending = false;
        if (m_musicWebJsIndex + 1 < m_musicWebJsCandidates.size()) {
            ++m_musicWebJsIndex;
            fetchJsHint(QUrl(m_musicWebJsCandidates.at(m_musicWebJsIndex)));
            return;
        }
        m_musicWebPossible = !m_musicWebTemplates.isEmpty();
        // 只有探测已经走到兜底（deferred）时才继续；否则候选还在跑，不能提前收尾。
        if (!m_musicWebPossible && m_musicWebDeferred) {
            m_musicWebDeferred = false;
            tryMusicWebFallback();
        }
    });

    QPointer<Prober> self(this);
    m_http->fetch(
        jsUrl, QByteArray(), headers,
        [self, generation, token, jsUrl](QNetworkReply *reply) {
            QByteArray raw;
            if (reply != nullptr) {
                if (!self.isNull() && token == self->m_musicWebJsToken)
                    raw = HttpClient::readAllLimited(reply, NetLimits::kJsonBytes);
                reply->deleteLater();
            }
            if (self.isNull() || self->m_finished || generation != self->m_runGeneration)
                return;
            if (token != self->m_musicWebJsToken)
                return;
            self->m_musicWebJsPending = false;
            if (!raw.isEmpty()) {
                const QStringList found =
                    searchTemplatesInScript(HtmlEncoding::decode(raw), jsUrl);
                for (const QString &tpl : found) {
                    if (!self->m_musicWebTemplates.contains(tpl))
                        self->m_musicWebTemplates.append(tpl);
                }
            }
            self->m_musicWebPossible = !self->m_musicWebTemplates.isEmpty();
            if (self->m_musicWebPossible) {
                if (self->m_musicWebDeferred) {
                    self->m_musicWebDeferred = false;
                    self->tryMusicWebFallback();
                }
                return;
            }
            if (self->m_musicWebJsIndex + 1 < self->m_musicWebJsCandidates.size()) {
                ++self->m_musicWebJsIndex;
                self->fetchJsHint(QUrl(self->m_musicWebJsCandidates.at(self->m_musicWebJsIndex)));
                return;
            }
            // 线索用尽：等候选跑完再走兜底，避免把还在探测的候选提前判死。
            if (self->m_musicWebDeferred) {
                self->m_musicWebDeferred = false;
                self->tryMusicWebFallback();
            }
        },
        NetLimits::kJsonBytes, m_origin);
}

/// @brief 接口型探查全部失败时，用首页发现的搜索入口尝试网页型音乐源。
void Prober::tryMusicWebFallback()
{
    if (m_finished || m_musicWebTried)
        return;
    // 导航搜索页还在路上：记下来等它回来再重入，不能把“搜索在二级页”的站
    // 直接判成不可搜。
    if (m_musicWebNavPending || m_musicWebJsPending) {
        m_musicWebDeferred = true;
        return;
    }
    if (!m_musicWebPossible || m_musicWebTemplates.isEmpty()) {
        m_musicWebTried = true;
        fail(diagnoseFailure());
        return;
    }
    // 一个模板试一次：首页给的入口可能不止一个（搜索框 + 搜索链接）。
    if (m_musicWebTemplateIndex >= m_musicWebTemplates.size()) {
        m_musicWebTried = true;
        fail(diagnoseFailure());
        return;
    }
    const QString tpl = m_musicWebTemplates.at(m_musicWebTemplateIndex++);

    startMusicWebValidation(tpl);
}

/// @brief 用给定搜索入口模板做一次网页型音乐试搜。
void Prober::startMusicWebValidation(const QString &tpl)
{
    // 入口模板 × 关键词会组合出多次试搜；不封顶时单站能跑几分钟，
    // 批量探测会被一条慢站拖住整批。
    if (m_musicWebValidationCount >= kMusicWebValidationMax) {
        m_musicWebTried = true;
        fail(diagnoseFailure());
        return;
    }
    ++m_musicWebValidationCount;
    QUrl origin = m_origin;
    if (!origin.isValid() || origin.host().isEmpty())
        origin = originOf(m_site);
    if (!origin.isValid() || origin.host().isEmpty()) {
        recordAttempt(tpl, 0, tr("网页型音乐源没有可用站点域名"));
        tryMusicWebFallback();
        return;
    }

    SourceConfig config;
    QString hostPart = origin.host().toLower();
    hostPart.replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")), QStringLiteral("_"));
    if (hostPart.isEmpty())
        hostPart = QStringLiteral("site");
    const QString suffix = QString::fromLatin1(
        QCryptographicHash::hash(origin.toString().toUtf8(), QCryptographicHash::Sha1)
            .toHex()
            .left(6));
    config.id = QStringLiteral("musicweb_") + hostPart + QLatin1Char('_') + suffix;
    config.name = m_siteName.isEmpty() ? origin.host() : m_siteName;
    if (!config.name.contains(QStringLiteral("网页")))
        config.name += tr("（网页源）");
    config.enabled = true;
    config.builtin = false; // 用户添加的网页源，允许删除
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("music_web");
    config.mediaType = MediaType::Music;
    config.urlTemplate = tpl;
    config.headers.insert(QStringLiteral("Referer"), m_origin.toString());

    if (!config.isValid()) {
        recordAttempt(tpl, 0, tr("网页型音乐源配置不完整"));
        tryMusicWebFallback();
        return;
    }

    // 词表可配置后条数不再固定为 2，这里取一次快照，避免同一次试搜里
    // 因为用户中途改词而前后取到不同长度。
    const QStringList keywords = musicWebKeywords();
    const QString keyword =
        keywords.value(m_musicWebKeywordIndex, keywords.first());

    // 轻量试搜：搜索页 + 前两条详情页；探测期还会对第一条音频地址做可播校验。
    MusicWebProvider *provider = new MusicWebProvider(config, m_http, this);
    m_musicWebValidator = provider;
    provider->setValidationMode(true);
    QPointer<MusicWebProvider> guard(provider);

    QTimer::singleShot(kMusicWebValidationTimeoutMs, this, [this, guard, tpl] {
        if (m_finished || guard.isNull() || m_musicWebValidator != guard)
            return;
        m_musicWebValidator->abort();
        m_musicWebValidator->deleteLater();
        m_musicWebValidator = nullptr;
        recordAttempt(tpl, 0, tr("网页型音乐试搜超时"));
        tryMusicWebFallback();
    });

    connect(provider, &SearchProviderBase::finished, this,
            [this, config, guard, tpl, keywords](const QString &sourceId,
                                                 const QVector<MediaItem> &items, int filtered,
                                                 const QString &error) {
                Q_UNUSED(sourceId)
                Q_UNUSED(filtered)
                if (m_finished)
                    return;
                if (m_musicWebValidator != guard)
                    return;
                if (!guard.isNull())
                    guard->deleteLater();
                m_musicWebValidator = nullptr;

                if (error.isEmpty() && !items.isEmpty()) {
                    acceptMusicWebConfig(config, items);
                    return;
                }
                recordAttempt(tpl, 0,
                              error.isEmpty() ? tr("网页型音乐试搜没有结果")
                                              : tr("网页型音乐试搜失败：%1").arg(error));
                // 关键词搜空时换一个词再试同一条入口：有些站对中文词没结果、
                // 或必须完整曲名才返回，直接判死会把能听的站漏掉。
                if (error.contains(QStringLiteral("没有解析到"))
                    && m_musicWebKeywordIndex + 1 < keywords.size()) {
                    ++m_musicWebKeywordIndex;
                    startMusicWebValidation(tpl);
                    return;
                }
                m_musicWebKeywordIndex = 0;
                tryMusicWebFallback();
            });

    provider->search(keyword, 3);
}
/// @brief 接受网页型音乐源并携带试搜样本返回。
void Prober::acceptMusicWebConfig(const SourceConfig &config, const QVector<MediaItem> &items)
{
    Result result = m_result;
    result.ok = true;
    result.siteKind = SiteKind::MusicWeb;
    result.mediaType = MediaType::Music;
    result.autoDetected = m_result.hintType != MediaType::Music;
    result.siteName = config.name;
    result.siteUrl = m_site;
    result.config = config;
    result.sampleCount = items.size();
    result.validationPasses = 1;
    result.validationNote = tr("网页型音乐源试搜命中 %1 条，已取到音频地址").arg(items.size());
    const int take = qMin(items.size(), 5);
    for (int i = 0; i < take; ++i) {
        QString line = items.at(i).displayName();
        const QString meta = items.at(i).metaLine();
        if (!meta.isEmpty())
            line += QStringLiteral("  ·  ") + meta;
        result.sampleTitles.append(line);
    }
    done(result);
}

/// @brief 接受接口型源并返回验证通过的样本。
void Prober::acceptConfig(const SourceConfig &config, const QVector<MediaItem> &items)
{
    Result result = m_result;
    result.ok = true;
    result.siteKind = SiteKind::JsonConfig;
    result.mediaType = config.mediaType;
    result.autoDetected = config.mediaType != m_result.hintType;
    result.siteName = config.name;
    result.siteUrl = m_site;
    result.config = config;
    result.sampleCount = items.size();
    result.validationPasses = m_validationPasses;
    result.validationNote = m_validationNote;
    const int take = qMin(items.size(), 5);
    for (int i = 0; i < take; ++i) {
        QString line = items.at(i).displayName();
        const QString meta = items.at(i).metaLine();
        if (!meta.isEmpty())
            line += QStringLiteral("  ·  ") + meta;
        result.sampleTitles.append(line);
    }
    m_validationFirstItems.clear();
    done(result);
}

/// @brief 汇总失败原因，优先给出最能指导用户修改的提示。
QString Prober::diagnoseFailure() const
{
    const bool music = (m_type == MediaType::Music);
    // 下载壳要排在最前面：这类页面 401/403 都可能没有，但结论只有一句
    // “这不是能播的站”，不该再往下写“候选路径全部 404”。
    if (m_shellPage)
        return tr("首页是应用下载页/推广壳（只有“下载 App”按钮，没有任何音视频痕迹和 vod 路由）："
                  "本站不提供可解析的媒体地址，探接口路径没有意义；请换一个真正能播的站址");
    if (m_denied > 0)
        return music
            ? tr("站点拒绝程序访问（HTTP 401/403，命中 %1 次）：音乐服务多为 Subsonic/Navidrome/Funkwhale/Jellyfin，需要用户名密码或 API key，不是路径问题")
                  .arg(m_denied)
            : tr("站点拒绝程序访问（HTTP 401/403，命中 %1 次）：拦的是访问方式，不是接口路径，换地址也没用，只能用浏览器打开")
                  .arg(m_denied);
    if (m_authRequired > 0)
        return tr("音乐接口返回认证失败（%1 次）：Subsonic/Navidrome 需要 u/p 或 token，Jellyfin/Ampache 需要 API key；公开 demo 凭据不会写进内置配置，请填带凭据的接口地址")
            .arg(m_authRequired);
    if (m_unauthorized > 0)
        return music
            ? tr("音乐接口提示未授权/已到期（%1 次）：需要有效的 API key 或账号，换公开 demo 地址通常无效")
                  .arg(m_unauthorized)
            : tr("接口返回“IP 未授权/已到期”（%1 次）：这不是路径问题，需要在资源站后台授权当前 IP 或更换有授权的域名")
                  .arg(m_unauthorized);
    if (m_xml > 0)
        return music
            ? tr("音乐接口返回 XML（%1 次）：Subsonic 默认 XML，请在地址后加 f=json；当前探查器只解析 JSON，XML 需要外部解析器")
                  .arg(m_xml)
            : tr("接口返回 XML（%1 次）：当前探查器只解析 JSON；如果站点同时提供 /at/json/，请改用 JSON 路径，否则需要手动配置外部解析器")
                  .arg(m_xml);
    if (m_connFail > 0 && m_notFound == 0 && m_notJson == 0)
        return tr("候选接口连接失败（%1 次）：%2；本机到该域名的连接被断开或超时，不是路径 404")
            .arg(m_connFail)
            .arg(m_homeOk ? tr("首页能打开，但接口请求连接失败")
                          : tr("首页也打不开，域名或网络不可达"));
    if (m_jsonNoItems > 0 && m_notFound == 0 && m_notJson == 0)
        return music
            ? tr("音乐接口返回 JSON 但没有结果数组（%1 次）：Subsonic 可能是认证失败（status=failed），或关键词参数不是 query/q/name/searchTerm")
                  .arg(m_jsonNoItems)
            : tr("接口返回 JSON 但没有结果数组（%1 次）：可能只支持分类/列表参数，或关键词参数名不是 wd")
                  .arg(m_jsonNoItems);
    if (m_jsonNoFields > 0 && m_notFound == 0)
        return music
            ? tr("音乐接口有结果数组但猜不出可播放字段（%1 次）：如果只有 id（Subsonic/Navidrome），应生成 /rest/stream?id={id} 模板；Jellyfin 用 /Audio/{id}/stream；只有网页链接的不算音频源")
                  .arg(m_jsonNoFields)
            : tr("接口有结果数组但猜不出标题/播放地址字段（%1 次）：该站点字段命名不标准，需要手动配置字段映射")
                  .arg(m_jsonNoFields);
    if (m_musicWebTried)
        return tr("已识别为网页型音乐站，但试搜没有拿到音频地址：搜索页可能改版、需要登录，"
                  "或音频由脚本动态生成；可以先保存为网页型音乐源，再在源管理里点“测试”确认");
    if (m_musicWebPossible)
        return tr("首页里有搜索入口，但没等到网页型音乐试搜：探测预算在接口候选上用完了，"
                  "把站点地址单独再探一次即可");
    if (m_webFallbackPossible || m_webFallbackTried)
        return tr("已识别为网页型影视站，但网页搜索试搜没有命中：站点搜索页可能改版、关闭搜索或需要登录；"
                  "可以先保存为网页型影视源，再在源管理里点“测试”确认");
    if (m_notJson > 0 && m_notFound == 0)
        return music
            ? tr("地址能访问但返回网页/播放器（%1 次），不是音乐 JSON 接口：请直接填 API 地址，例如 /rest/search3?f=json、/v1/tracks/search?query=...&app_name=MVP、/api/query?f=json&search=")
                  .arg(m_notJson)
            : tr("地址能访问但返回的是网页（%1 次），不是 JSON 接口：请直接填接口地址，例如 https://域名/api.php/provide/vod/")
                  .arg(m_notJson);
    if (m_homeOk) {
        if (m_connFail > 0) {
            return tr("首页能打开，但候选接口里有 %1 次连接失败、%2 次 404：先确认接口域名/端口可用，再检查路径")
                .arg(m_connFail)
                .arg(m_notFound);
        }
        return music
            ? tr("首页能打开，但 %1 条候选路径全部 404：这个站可能只有网页/播放器，没有公开音乐 API，需要它的接口地址（如 /rest/search3、/api/v1/tracks）")
                  .arg(m_notFound)
            : tr("首页能打开，但 %1 条候选路径全部 404：这个站很可能只有网页、没有采集接口，需要它的接口地址（形如 https://域名/api.php/provide/vod/）")
                  .arg(m_notFound);
    }
    return music
        ? tr("没有找到可用的音乐接口地址：这个网站可能不是标准 JSON API，需要手动配置，或先填带认证的 Subsonic/Jellyfin 地址")
        : tr("没有找到可用的接口地址，这个网站可能不是标准 JSON 接口，需要手动配置");
}

/// @brief 探查失败收尾：中止在途请求并发出带诊断的失败结果。
void Prober::fail(const QString &error)
{
    Result result = m_result;
    result.ok = false;
    result.mediaType = m_result.hintType;
    result.siteName = m_siteName;
    result.siteUrl = m_site;
    result.error = error;
    if (m_denied > 0 || m_authRequired > 0)
        result.siteKind = SiteKind::AuthRequired;
    else if (m_xml > 0)
        result.siteKind = SiteKind::XmlOnly;
    else if (m_webFallbackPossible || m_webFallbackTried)
        result.siteKind = SiteKind::WebOnlyNoApi;
    else
        result.siteKind = SiteKind::Unknown;
    done(result);
}

/// @brief 探查结束：只发出一次结果并延迟删除自身。
void Prober::done(const Result &result)
{
    if (m_finished)
        return;
    m_finished = true;
    // 先摘成员再 abort：abort 可能同步触发该 provider 的 finished 回调，
    // 回调里看到成员已空就不会再驱动旧一轮探查。最后 deleteLater 回收。
    if (m_validator != nullptr) {
        ConfigSearchProvider *validator = m_validator;
        m_validator = nullptr;
        validator->abort();
        validator->deleteLater();
    }
    if (m_webValidator != nullptr) {
        MaccmsWebProvider *validator = m_webValidator;
        m_webValidator = nullptr;
        validator->abort();
        validator->deleteLater();
    }
    emit finished(result);
}

} // namespace SourceProbe
