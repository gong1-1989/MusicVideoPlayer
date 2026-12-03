#ifndef SEARCHQUERY_H
#define SEARCHQUERY_H

#include <QString>
#include <QStringList>

/// 搜索意图：普通关键词 / 最新内容 / 随机推荐。
/// 只在用户输入是纯口语词时触发，带具体内容词的查询保持 Normal。
enum class SearchIntent {
    Normal,
    Latest,
    Random
};

/// 一次搜索关键词的解析结果。
/// 只做纯文本归一化和意图提取，不参与网络请求；Provider 接收轻量改写后的关键词。
struct SearchQuery
{
    QString raw;                 ///< 用户原始输入（已 trim）
    QString normalized;          ///< 全半角/大小写/标点归一化后的完整文本
    QString matchText;           ///< 去掉明确质量词后用于标题匹配的文本
    QStringList tokens;          ///< 归一化后的全部查询词
    QStringList matchTokens;     ///< 去掉质量词后的查询词，用于词覆盖率打分
    QString qualityHint;         ///< 查询里明确写出的 4K/1080P/无损 等
    QString yearHint;            ///< 独立的 19xx/20xx 年份
    QString seasonHint;          ///< 第二季 / Season 2 等季标记
    QString episodeHint;         ///< 第1集 / EP1 等集标记
    /// 口语化内容发现意图；Normal 时其余字段按普通关键词搜索使用。
    SearchIntent intent = SearchIntent::Normal;

    /// 发给 Provider 的关键词：去掉明确质量词；没有质量词时保持原始输入。
    QString searchKeyword;
    /// 某个源成功但返回 0 条时，允许再试一次的更短关键词；空表示不重试。
    QString retryKeyword;

    /// 解析关键词：识别质量词、年份、季集，并生成排序用的匹配文本。
    static SearchQuery parse(const QString &keyword);

    /// 归一化文本：全半角统一、转小写、去掉空白和标点，只用于比较。
    static QString normalize(const QString &text);
};

#endif // SEARCHQUERY_H
