#ifndef PROBEWORDS_H
#define PROBEWORDS_H

#include <QString>
#include <QStringList>
#include <QVector>

/// @brief 探测词典：把“试搜关联词 / 音乐站特征词 / 搜索参数名”从代码里搬到配置。
///
/// 这三张词表是随站点环境变化的，写死在 SourceProbe 里意味着每次遇到新站都
/// 要改代码、重编译。这里改成两层：
/// - 内置层：`:/probe-rules.json`，随程序发布，用户看得到但改不了、删不掉；
/// - 用户层：`Data/probe-words.json`，只存用户自己新增的词与对内置词的禁用名单。
/// 读取时按“内置在前、用户在后”合并，禁用名单按 `<group>:<text>` 这个稳定 key 匹配。
namespace ProbeWords {

/// 三张词表的分组。分组决定它参与哪一步判定，不能混用。
enum class Group {
    Keyword,      ///< 试搜关联词：探测网页型音乐源时真正拿去做一次搜索
    HomeWord,     ///< 音乐站特征词：判断首页是不是“能听歌的站”
    KeywordField, ///< 搜索参数名：判断首页表单/接口参数是不是搜索框
};

QString groupId(Group group);
QString groupTitle(Group group);
bool groupFromId(const QString &id, Group *group);

struct Entry
{
    QString text;
    Group group = Group::Keyword;
    /// 只有 Keyword 用：music / video / any。其余分组的词对两种类型都生效。
    QString type;
    bool builtin = true;
    bool enabled = true;

    /// 稳定标识 `<group>:<text>`，用于把用户层的“禁用/新增”对应回内置清单。
    QString key() const;
};

/// 合并后的全部词条：内置在前，用户新增在后；已按 key 去重。
QVector<Entry> entries();

/// 启用中的试搜关联词（音乐源验证用），保持内置顺序在前、用户词在后。
QStringList musicValidationKeywords();
/// 启用中的音乐站特征词。
QStringList homeWords();
/// 启用中的搜索参数名。
QStringList keywordFields();

/// 保存用户层：只写非内置词条与内置词条的禁用名单，内置清单本身永不落盘。
bool saveUserConfig(const QVector<Entry> &all, QString *error = nullptr);

/// 重新读盘（保存后或用户手工改了文件时调用）。失败时保留上一次可用内容。
bool reload(QString *error = nullptr);

} // namespace ProbeWords

#endif // PROBEWORDS_H
