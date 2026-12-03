/// @file SearchRanker.cpp
/// @brief 搜索结果相关性打分、音乐/影视分组与同内容优选。
#include "net/SearchRanker.h"

#include <QHash>
#include <QStringList>

#include <algorithm>

namespace {

/// 品质只作为同分时的排序依据，不能压过标题/歌手的相关性。
int qualityRank(const QString &quality)
{
    const QString text = quality.toUpper();
    if (text.contains(QLatin1String("4K")))
        return 5;
    if (text.contains(QLatin1String("1080")) || text.contains(QStringLiteral("无损"))
        || text.contains(QLatin1String("HDR")))
        return 4;
    if (text.contains(QLatin1String("720")) || text.contains(QLatin1String("HQ"))
        || text.contains(QStringLiteral("高清")))
        return 3;
    if (text.contains(QLatin1String("标清")))
        return 1;
    return 2;
}

int typeOrder(const MediaItem &item)
{
    return item.type == MediaType::Music ? 0 : 1;
}

struct ScoredItem
{
    MediaItem item;
    int score = 0;
    int order = 0;
};

bool betterThan(const ScoredItem &candidate, const ScoredItem &current)
{
    if (candidate.score != current.score)
        return candidate.score > current.score;
    const int candidateQuality = qualityRank(candidate.item.quality);
    const int currentQuality = qualityRank(current.item.quality);
    if (candidateQuality != currentQuality)
        return candidateQuality > currentQuality;
    // 同分同品质时，优先有备用线路的结果：主线路失效时仍可能播放。
    const bool candidateHasAlternates = !candidate.item.alternateUrls.isEmpty();
    const bool currentHasAlternates = !current.item.alternateUrls.isEmpty();
    if (candidateHasAlternates != currentHasAlternates)
        return candidateHasAlternates;
    return false;
}

} // namespace

/// @brief 归一化搜索文本，消除全半角、大小写、空白和标点差异。
QString SearchRanker::normalizeForMatch(const QString &text)
{
    return SearchQuery::normalize(text);
}

/// @brief 兼容旧调用：先把原始关键词解析成 SearchQuery。
int SearchRanker::relevanceScore(const MediaItem &item, const QString &keyword)
{
    return relevanceScore(item, SearchQuery::parse(keyword));
}

/// @brief 计算关键词与条目的相关性分数。
/// @param item 搜索结果条目。
/// @param query 已解析的关键词，含匹配文本、查询词和质量/年份提示。
/// @return 非负分数；空查询返回 0，调用方仍可按类型/源顺序稳定排列。
int SearchRanker::relevanceScore(const MediaItem &item, const SearchQuery &query)
{
    // 最新/随机是“发现”而不是“关键词命中”：标题里恰好出现“最新”不能让
    // 某条结果额外加权，否则接口的时间顺序会被打乱。
    if (query.intent != SearchIntent::Normal)
        return 0;

    const QString q = query.matchText.isEmpty() ? query.normalized : query.matchText;
    if (q.isEmpty())
        return 0;

    const QString title = normalizeForMatch(item.title);
    const QString artist = normalizeForMatch(item.artist);
    const QString description =
        normalizeForMatch(item.description + QLatin1Char(' ') + item.genre
                          + QLatin1Char(' ') + item.year);

    int score = 0;
    // 标题仍是第一意图。查询“周杰伦稻香”时标题“稻香”不包含整串，
    // 反向包含把这种情况补回来，避免只有歌手+标题组合才能命中。
    int titleScore = 0;
    if (title == q)
        titleScore = 260;
    else if (title.startsWith(q))
        titleScore = 200;
    else if (title.contains(q))
        titleScore = 160;
    else if (title.size() >= 2 && q.contains(title))
        titleScore = 100;
    score += titleScore;

    // 中文常把歌手和歌名连写、英文常把多个单词连写；单看 title/artist
    // 两个字段会漏判，组合字段能直接覆盖“周杰伦稻香”这类输入。
    // 只在标题本身没有命中（或只靠反向包含）时补分；否则“稻香现场版”
    // 会因为带了歌手而反超标题完全匹配的“稻香”。
    if (!artist.isEmpty() && titleScore <= 100) {
        const QString artistTitle = artist + title;
        const QString titleArtist = title + artist;
        if (artistTitle == q || titleArtist == q)
            score += 210;
        else if (artistTitle.contains(q) || titleArtist.contains(q))
            score += 140;
    }

    if (artist == q)
        score += 90;
    else if (!artist.isEmpty() && artist.contains(q))
        score += 60;

    // 逐词覆盖：多词查询里只命中一个常见词的结果不能和全命中的并列。
    bool allTokensMatched = true;
    int tokenCount = 0;
    for (const QString &token : query.matchTokens) {
        if (token.isEmpty() || token == q)
            continue;
        ++tokenCount;
        if (title.contains(token))
            score += 30;
        else if (artist.contains(token))
            score += 25;
        else if (description.contains(token))
            score += 8;
        else
            allTokensMatched = false;
    }
    if (tokenCount > 0 && allTokensMatched)
        score += 30;

    // 简介命中是弱信号；只在标题/歌手都没有命中时提供兜底相关性。
    if (score == 0 && !description.isEmpty() && description.contains(q))
        score += 10;

    // 查询明确写了画质/音质时，达标条目加分；空品质不能冒充达标。
    if (!query.qualityHint.isEmpty() && !item.quality.isEmpty()
        && qualityRank(item.quality) >= qualityRank(query.qualityHint)) {
        score += 15;
    }

    // 年份只做温和修正：命中加分，明确不符扣分，但没有年份字段时不猜。
    if (!query.yearHint.isEmpty() && !item.year.isEmpty()) {
        if (item.year == query.yearHint)
            score += 20;
        else
            score -= 15;
    }

    // 季/集标记只在标题里实际出现时加分，不强行过滤其它季。
    if (!query.seasonHint.isEmpty()) {
        const QString season = normalizeForMatch(query.seasonHint);
        if (!season.isEmpty() && title.contains(season))
            score += 15;
    }
    if (!query.episodeHint.isEmpty()) {
        const QString episode = normalizeForMatch(query.episodeHint);
        if (!episode.isEmpty() && title.contains(episode))
            score += 10;
    }

    // 有备用线路意味着主地址失效后还有回退空间，作为很小的正向信号。
    if (!item.alternateUrls.isEmpty())
        score += 5;

    // 试听/电台不是用户搜索完整歌曲时的首选，但不能直接过滤；
    // 降权后仍可在没有完整条目时被看到。
    if (item.streamScope == QLatin1String("preview"))
        score -= 30;
    if (item.streamScope == QLatin1String("radio"))
        score -= 40;
    return qMax(0, score);
}

/// @brief 兼容旧调用：先把原始关键词解析成 SearchQuery。
QVector<MediaItem> SearchRanker::rankAndDedupe(const QVector<MediaItem> &items,
                                               const QString &keyword)
{
    return rankAndDedupe(items, SearchQuery::parse(keyword));
}

/// @brief 按类型分组、组内相关性排序，并按 mediaIdentity 去重。
/// @param items 各源原始结果，顺序通常就是源配置顺序。
/// @param query 已解析的关键词，供相关性打分复用。
/// @return 音乐组在前、影视组在后；组内分数高在前，同分保持原源顺序。
QVector<MediaItem> SearchRanker::rankAndDedupe(const QVector<MediaItem> &items,
                                               const SearchQuery &query)
{
    QVector<ScoredItem> unique;
    unique.reserve(items.size());
    QHash<QString, int> bestIndexByIdentity;
    bestIndexByIdentity.reserve(items.size());

    for (int i = 0; i < items.size(); ++i) {
        const MediaItem &item = items.at(i);
        if (!item.isValid())
            continue;
        ScoredItem candidate{item, relevanceScore(item, query), i};
        const QString identity = mediaIdentity(item);
        const auto existing = bestIndexByIdentity.constFind(identity);
        if (existing == bestIndexByIdentity.cend()) {
            bestIndexByIdentity.insert(identity, unique.size());
            unique.append(candidate);
            continue;
        }
        // 同一内容可能被多个源返回；保留更相关、品质更好、带备用线路的那条，
        // 不能像普通去重那样“先到先得”，否则首个坏源会挡住后面的好线路。
        if (betterThan(candidate, unique.at(existing.value())))
            unique[existing.value()] = candidate;
    }

    const bool preserveProviderOrder = query.intent != SearchIntent::Normal;
    std::stable_sort(unique.begin(), unique.end(),
                     [preserveProviderOrder](const ScoredItem &a, const ScoredItem &b) {
        if (typeOrder(a.item) != typeOrder(b.item))
            return typeOrder(a.item) < typeOrder(b.item);
        if (!preserveProviderOrder) {
            if (a.score != b.score)
                return a.score > b.score;
            const int aQuality = qualityRank(a.item.quality);
            const int bQuality = qualityRank(b.item.quality);
            if (aQuality != bQuality)
                return aQuality > bQuality;
        }
        return a.order < b.order;
    });

    QVector<MediaItem> result;
    result.reserve(unique.size());
    for (const ScoredItem &entry : std::as_const(unique))
        result.append(entry.item);
    return result;
}
