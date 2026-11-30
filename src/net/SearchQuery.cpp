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
/// @return 归一化文本、匹配文本、查询词和轻量意图提示。
SearchQuery SearchQuery::parse(const QString &keyword)
{
    SearchQuery query;
    query.raw = keyword.trimmed();

    const QStringList rawTokens = splitRawTokens(query.raw);
    for (const QString &rawToken : rawTokens) {
        const QString token = normalize(rawToken);
        if (token.isEmpty())
            continue;

        query.tokens.append(token);
        // 明确质量词只作为加分提示，不进标题匹配串；否则“庆余年 4K”
        // 会拿“庆余年4k”去和“庆余年”比，标题完全匹配永远不成立。
        if (isQualityToken(token)) {
            if (query.qualityHint.isEmpty())
                query.qualityHint = rawToken.trimmed();
            continue;
        }
        query.matchTokens.append(token);
        if (query.yearHint.isEmpty() && isYearToken(token))
            query.yearHint = token;
    }

    // 年份只在有其他内容词时从匹配串里剥离；“2012”这种整串就是片名的输入
    // 必须保留，否则会把标题完全匹配降成空查询。
    if (!query.yearHint.isEmpty() && query.matchTokens.size() > 1)
        query.matchTokens.removeAll(query.yearHint);

    query.matchText = query.matchTokens.join(QString());
    if (query.matchText.isEmpty())
        query.matchText = normalize(query.raw);
    query.normalized = normalize(query.raw);

    // 季/集标记不参与召回改写，只在排序时给标题命中的结果加分。
    static const QRegularExpression seasonPattern(
        QStringLiteral("第[一二三四五六七八九十0-9]+季|season\\d+"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch seasonMatch = seasonPattern.match(query.normalized);
    if (seasonMatch.hasMatch())
        query.seasonHint = seasonMatch.captured(0);

    static const QRegularExpression episodePattern(
        QStringLiteral("第[一二三四五六七八九十0-9]+[集话]|ep\\d+"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch episodeMatch = episodePattern.match(query.normalized);
    if (episodeMatch.hasMatch())
        query.episodeHint = episodeMatch.captured(0);

    return query;
}
