/// @file SearchQuery.cpp
/// @brief 搜索关键词归一化与轻量意图解析；只做纯文本计算，不发请求。
#include "net/SearchQuery.h"

#include <QRegularExpression>

namespace {

/// 只把独立、明确的画质/音质词当提示，避免把标题里的“高清修复”等误删。
bool isQualityToken(const QString &token)
{
    static const QStringList qualities = {
        QStringLiteral("4k"),   QStringLiteral("2160p"), QStringLiteral("1080p"),
        QStringLiteral("1080"), QStringLiteral("720p"),  QStringLiteral("720"),
        QStringLiteral("hdr"),  QStringLiteral("uhd"),   QStringLiteral("bluray"),
        QStringLiteral("bd"),   QStringLiteral("hq"),    QStringLiteral("flac"),
        QStringLiteral("无损"), QStringLiteral("高清"), QStringLiteral("标清"),
        QStringLiteral("蓝光"),
    };
    return qualities.contains(token);
}

/// 按空白和中英文标点切词；保留数字、字母和中文连续串。
QStringList splitRawTokens(const QString &text)
{
    static const QRegularExpression separator(
        QStringLiteral("[\\s，,、；;：:·/|\\-（）()【】。！？!?]+"));
    return text.split(separator, Qt::SkipEmptyParts);
}

bool isYearToken(const QString &token)
{
    static const QRegularExpression yearPattern(QStringLiteral("^(?:19|20)\\d{2}$"));
    return yearPattern.match(token).hasMatch();
}

const QRegularExpression &seasonPattern()
{
    static const QRegularExpression pattern(
        QStringLiteral("第[一二三四五六七八九十0-9]+季|season\\d+"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern;
}

const QRegularExpression &episodePattern()
{
    static const QRegularExpression pattern(
        QStringLiteral("第[一二三四五六七八九十0-9]+[集话]|ep\\d+"),
        QRegularExpression::CaseInsensitiveOption);
    return pattern;
}

/// 季/集只有独立成词时才从召回关键词里剥离；“庆余年第二季”连写时保留原词。
bool isExactSeasonToken(const QString &token)
{
    const QRegularExpressionMatch match = seasonPattern().match(token);
    return match.hasMatch() && match.capturedStart() == 0
           && match.capturedLength() == token.size();
}

bool isExactEpisodeToken(const QString &token)
{
    const QRegularExpressionMatch match = episodePattern().match(token);
    return match.hasMatch() && match.capturedStart() == 0
           && match.capturedLength() == token.size();
}

} // namespace

/// @brief 归一化文本：全半角统一、转小写、去掉空白和标点。
/// @param text 原始文本。
/// @return 只保留字母、数字和小写中文的匹配串。
QString SearchQuery::normalize(const QString &text)
{
    QString normalized;
    normalized.reserve(text.size());
    for (const QChar ch : text.normalized(QString::NormalizationForm_KC)) {
        if (ch.isLetterOrNumber())
            normalized.append(ch.toLower());
    }
    return normalized;
}

/// @brief 解析一次搜索关键词。
/// @param keyword 用户输入。
/// @return 归一化文本、匹配文本、召回关键词和轻量意图提示。
SearchQuery SearchQuery::parse(const QString &keyword)
{
    SearchQuery query;
    query.raw = keyword.trimmed();

    const QStringList rawTokens = splitRawTokens(query.raw);
    QStringList providerTokens;
    QStringList retryTokens;
    for (const QString &rawToken : rawTokens) {
        const QString token = normalize(rawToken);
        if (token.isEmpty())
            continue;

        query.tokens.append(token);
        // 明确质量词只作为加分提示，不进标题匹配串，也不发给源。
        // 否则“庆余年 4K”会拿“庆余年4k”去搜，标题完全匹配永远不成立。
        if (isQualityToken(token)) {
            if (query.qualityHint.isEmpty())
                query.qualityHint = rawToken.trimmed();
            continue;
        }

        providerTokens.append(rawToken.trimmed());
        query.matchTokens.append(token);
        if (query.yearHint.isEmpty() && isYearToken(token))
            query.yearHint = token;

        // 空结果降级时再去掉年份/季/集；第一次请求仍保留这些限定词。
        if (!isYearToken(token) && !isExactSeasonToken(token)
            && !isExactEpisodeToken(token)) {
            retryTokens.append(rawToken.trimmed());
        }
    }

    // 年份只在有其他内容词时从匹配串里剥离；“2012”这种整串就是片名的输入
    // 必须保留，否则会把标题完全匹配降成空查询。
    if (!query.yearHint.isEmpty() && query.matchTokens.size() > 1)
        query.matchTokens.removeAll(query.yearHint);

    query.matchText = query.matchTokens.join(QString());
    if (query.matchText.isEmpty())
        query.matchText = normalize(query.raw);
    query.normalized = normalize(query.raw);

    // 没有质量词时保持用户原样输入，避免改写改变源站检索语义；
    // 有质量词时才把去掉修饰词的版本发给 Provider。
    query.searchKeyword = query.qualityHint.isEmpty()
                              ? query.raw
                              : providerTokens.join(QLatin1Char(' '));
    if (query.searchKeyword.isEmpty())
        query.searchKeyword = query.raw;

    query.retryKeyword = retryTokens.join(QLatin1Char(' '));
    // 降级后与第一次完全相同就不算重试，避免空结果源白跑两遍。
    if (normalize(query.retryKeyword).isEmpty()
        || normalize(query.retryKeyword) == normalize(query.searchKeyword)) {
        query.retryKeyword.clear();
    }

    // 季/集标记保留在匹配串里；排序时只给标题命中的结果加分。
    const QRegularExpressionMatch seasonMatch = seasonPattern().match(query.normalized);
    if (seasonMatch.hasMatch())
        query.seasonHint = seasonMatch.captured(0);

    const QRegularExpressionMatch episodeMatch = episodePattern().match(query.normalized);
    if (episodeMatch.hasMatch())
        query.episodeHint = episodeMatch.captured(0);

    return query;
}
