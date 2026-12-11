#ifndef PROBEWORDS_H
#define PROBEWORDS_H

#include <QString>
#include <QStringList>
#include <QVector>

/// @brief 探测词典：把词表与候选路径从代码里搬到配置。
///
/// 这些表是随站点环境变化的，写死在 SourceProbe 里意味着每次遇到新站都要
/// 改代码、重编译。这里分两种：
/// - 词表两层：内置层在 `:/probe-rules.json`（用户看得到、改不了、删不掉），
///   用户层在 `Data/probe-words.json`，只存用户新增的词与对内置词的禁用名单；
/// - 路径表只有内置层：影视 10 条、音乐 11 条接口模板 + 11 条音乐站兜底猜测。
///   路径模板不是“词”，不进面板也不落用户文件，改条数由探测预算自适应兜住。
namespace ProbeWords {

/// 词表分组。分组决定它参与哪一步判定，不能混用。
enum class Group {
    Keyword,           ///< 试搜关联词：探测网页型音乐源时真正拿去做一次搜索
    HomeWord,          ///< 音乐站特征词：判断首页是不是“能听歌的站”
    KeywordField,      ///< 搜索参数名：判断首页表单/接口参数是不是搜索框
    VideoHomeWord,     ///< 影视站特征词：首页正文命中即认苹果 CMS/影视站
    VideoPathWord,     ///< 影视路径特征词：正文或路径里出现即认搜索/详情路由
    DownloadShellWord, ///< 下载壳特征词：首页只剩“下载 App”按钮时判定为推广页
    UnauthorizedHint,  ///< 接口授权提示词：区分 IP 未授权/到期与普通 HTTP 失败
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
    /// 弱词：单独命中不成立，同一组里要凑够 2 个不同弱词才算。
    /// 英语站名/后缀类词（music、mp3、m3u8）在宣传页和应用壳里同样常见，
    /// 单个命中就把站点判成音乐站/影视站是误判的主要来源。
    bool weak = false;

    /// 稳定标识 `<group>:<text>`，用于把用户层的“禁用/新增”对应回内置清单。
    QString key() const;
};

/// 某个分组里全部启用中的词条（调用方需要区分强弱词时用它）。
QVector<Entry> groupEntries(Group group);

/// 合并后的全部词条：内置在前，用户新增在后；已按 key 去重。
QVector<Entry> entries();

/// 启用中的试搜关联词（音乐源验证用），保持内置顺序在前、用户词在后。
QStringList musicValidationKeywords();
/// 启用中的影视试搜词（影视源/接口验证用），同样保持内置顺序在前。
QStringList videoValidationKeywords();
/// 启用中的音乐站特征词。
QStringList homeWords();
/// 启用中的搜索参数名。
QStringList keywordFields();
/// 启用中的影视站特征词（首页正文命中即认）。
QStringList videoHomeWords();
/// 启用中的影视路径特征词（正文或 URL 路径命中即认）。
QStringList videoPathWords();
/// 启用中的下载壳特征词（首页无音视频痕迹、只剩下载 App 文案时判推广页）。
QStringList downloadShellWords();
/// 启用中的接口授权提示词（正文命中即把该候选项判为 IP 未授权/到期）。
QStringList unauthorizedHints();

/// 内置候选接口模板（只读，不进面板）：影视、音乐，以及音乐站的兜底搜索猜测。
QStringList videoPaths();
QStringList musicPaths();
QStringList musicSearchGuesses();
/// 影视站的兜底搜索入口猜测（首页既没有表单也没有搜索链接时用）。
QStringList videoSearchGuesses();

/// 影视详情页 / 播放页 / 线路号的 href 正则片段（不带引号包裹）。
/// videoSidPatterns 的每个片段都含且只含一个捕获组，用来取线路号。
QStringList videoDetailPatterns();
QStringList videoPlayPatterns();
QStringList videoSidPatterns();

/// 按域名覆盖的站点规则：只在 sites 段里显式登记过的站点才有。
struct SiteRule
{
    QString host;            ///< 不带协议和路径的主机名（小写）
    QString searchTemplate;  ///< 站内搜索入口，含 {keyword}
    QStringList detailPatterns; ///< 该站自己的详情页片段，排在全局片段之前
    QStringList playPatterns;   ///< 该站自己的播放页片段，排在全局片段之前
    QString verified;        ///< 最近一次实网验证日期
    QString note;            ///< 验证结论（取到哪条链、什么 404）
};

/// 取某个主机名的覆盖规则；没有登记时返回 false。
bool siteRuleFor(const QString &host, SiteRule *rule);
/// 全部登记的站点规则（面板只读展示用）。
QVector<SiteRule> siteRules();

/// 保存用户层：只写非内置词条与内置词条的禁用名单，内置清单本身永不落盘。
bool saveUserConfig(const QVector<Entry> &all, QString *error = nullptr);

/// 重新读盘（保存后或用户手工改了文件时调用）。失败时保留上一次可用内容。
bool reload(QString *error = nullptr);

} // namespace ProbeWords

#endif // PROBEWORDS_H
