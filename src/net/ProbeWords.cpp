/// @file ProbeWords.cpp
/// @brief 探测词典的读取、合并与保存实现。
#include "net/ProbeWords.h"

#include "storage/StoragePaths.h"
#include "util/Logging.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QSet>

Q_LOGGING_CATEGORY(lcProbeWords, "mvp.net.probewords")

namespace {

/// 内置词典：编译进 exe 的 qrc，用户改不了。
const char *const kBuiltinResource = ":/probe-rules.json";
/// 用户层：只存用户新增的词与内置词的禁用名单，放在程序目录 Data/ 下。
const char *const kUserFileName = "probe-words.json";
/// 合并后的缓存；首次访问或 reload() 后生效。
QVector<ProbeWords::Entry> g_entries;
bool g_loaded = false;

/// 内置路径表：只读，不参与用户层合并（路径模板不是“词”，也不该逐个启用/禁用）。
QStringList g_videoPaths;
QStringList g_musicPaths;
QStringList g_musicGuesses;

void normalize(ProbeWords::Entry *entry)
{
    entry->text = entry->text.trimmed();
    // 特征词与参数名是按小写正文/属性名匹配的，存进来就统一成小写，
    // 免得用户在面板里填 "MP3" 之后永远匹配不到。
    if (entry->group != ProbeWords::Group::Keyword)
        entry->text = entry->text.toLower();
    if (entry->type.trimmed().isEmpty())
        entry->type = QStringLiteral("any");
    entry->type = entry->type.trimmed().toLower();
}

QVector<ProbeWords::Entry> fallbackBuiltin()
{
    // 资源缺失时的兜底：正常发布包里这些词都在 probe-rules.json，
    // 这里只保证程序的探测不会因为缺一份资源而一个词都没有。
    using ProbeWords::Entry;
    using ProbeWords::Group;
    QVector<Entry> out;
    auto append = [&out](Group group, const QString &text, const QString &type) {
        Entry entry;
        entry.group = group;
        entry.text = text;
        entry.type = type;
        entry.builtin = true;
        entry.enabled = true;
        normalize(&entry);
        out.append(entry);
    };
    append(Group::Keyword, QStringLiteral("夜曲"), QStringLiteral("music"));
    append(Group::Keyword, QStringLiteral("love"), QStringLiteral("music"));
    const QStringList home = {QStringLiteral("音乐"), QStringLiteral("歌曲"),
                              QStringLiteral("歌单"), QStringLiteral("听歌"),
                              QStringLiteral("电台"), QStringLiteral("有声"),
                              QStringLiteral("专辑"), QStringLiteral("歌手"),
                              QStringLiteral("曲库"), QStringLiteral("mp3"),
                              QStringLiteral("audio"), QStringLiteral("music"),
                              QStringLiteral("song"), QStringLiteral("track"),
                              QStringLiteral("album"), QStringLiteral("playlist"),
                              QStringLiteral("flac"), QStringLiteral("m4a")};
    for (const QString &word : home)
        append(Group::HomeWord, word, QStringLiteral("any"));
    const QStringList fields = {QStringLiteral("wd"),       QStringLiteral("keyword"),
                                QStringLiteral("keywords"), QStringLiteral("key"),
                                QStringLiteral("searchkey"), QStringLiteral("searchword"),
                                QStringLiteral("kw"),       QStringLiteral("q"),
                                QStringLiteral("s"),        QStringLiteral("k"),
                                QStringLiteral("w"),        QStringLiteral("word"),
                                QStringLiteral("text"),     QStringLiteral("str"),
                                QStringLiteral("query")};
    for (const QString &field : fields)
        append(Group::KeywordField, field, QStringLiteral("any"));
    const QStringList vhome = {QStringLiteral("maccms"), QStringLiteral("苹果cms"),
                               QStringLiteral("苹果 cms"), QStringLiteral("mac cms")};
    for (const QString &word : vhome)
        append(Group::VideoHomeWord, word, QStringLiteral("any"));
    const QStringList vpath = {QStringLiteral("/index.php/vod/"), QStringLiteral("vodsearch"),
                               QStringLiteral("voddetail"), QStringLiteral("ajax/suggest")};
    for (const QString &word : vpath)
        append(Group::VideoPathWord, word, QStringLiteral("any"));
    return out;
}

/// 读一组词：既接受对象数组（可带 type/note），也接受纯字符串数组。
void readWords(const QJsonObject &root, const char *name, ProbeWords::Group group,
               QVector<ProbeWords::Entry> *out)
{
    const QJsonArray array = root.value(QLatin1String(name)).toArray();
    for (const QJsonValue &value : array) {
        ProbeWords::Entry entry;
        entry.group = group;
        entry.builtin = true;
        entry.enabled = true;
        if (value.isString()) {
            entry.text = value.toString();
        } else if (value.isObject()) {
            const QJsonObject object = value.toObject();
            entry.text = object.value(QStringLiteral("text")).toString();
            entry.type = object.value(QStringLiteral("type")).toString();
        }
        normalize(&entry);
        if (!entry.text.isEmpty())
            out->append(entry);
    }
}

QVector<ProbeWords::Entry> parseBuiltin(const QJsonObject &root)
{
    QVector<ProbeWords::Entry> out;
    readWords(root, "validateKeywords", ProbeWords::Group::Keyword, &out);
    readWords(root, "musicHomeWords", ProbeWords::Group::HomeWord, &out);
    readWords(root, "keywordFields", ProbeWords::Group::KeywordField, &out);
    readWords(root, "videoHomeWords", ProbeWords::Group::VideoHomeWord, &out);
    readWords(root, "videoPathWords", ProbeWords::Group::VideoPathWord, &out);
    return out;
}

/// 读一组路径模板：纯字符串数组，空串丢掉。这些模板只来自内置层。
QStringList readPaths(const QJsonObject &root, const char *name)
{
    QStringList out;
    for (const QJsonValue &value : root.value(QLatin1String(name)).toArray()) {
        const QString text = value.toString().trimmed();
        if (!text.isEmpty())
            out.append(text);
    }
    return out;
}

/// 内置路径表缺失时的兜底：只保住“有东西可试”，条数与发布版保持一致。
void fallbackPaths(QStringList *video, QStringList *music, QStringList *guesses)
{
    *video = {QStringLiteral("/api.php/provide/vod/?ac=detail&wd={keyword}"),
              QStringLiteral("/api.php/provide/vod/?ac=videolist&wd={keyword}"),
              QStringLiteral("/api.php/provide/vod/?ac=list&wd={keyword}"),
              QStringLiteral("/api.php/provide/vod/at/json/?ac=detail&wd={keyword}"),
              QStringLiteral("/index.php/ajax/data?mid=1&wd={keyword}&limit={limit}"),
              QStringLiteral("/inc/api.php?ac=detail&wd={keyword}"),
              QStringLiteral("/inc/api_mac10.php?ac=detail&wd={keyword}"),
              QStringLiteral("/inc/api_mac_m3u8.php?ac=detail&wd={keyword}"),
              QStringLiteral("/api.php/provide/vod?ac=detail&wd={keyword}"),
              QStringLiteral("/api.php/provide/vod/?wd={keyword}")};
    *music = {QStringLiteral("/search?term={keyword}&media=music&limit={limit}"),
              QStringLiteral("/rest/search3?query={keyword}&songCount={limit}&f=json"),
              QStringLiteral("/rest/search2?query={keyword}&songCount={limit}&f=json"),
              QStringLiteral("/rest/search?query={keyword}&songCount={limit}&f=json"),
              QStringLiteral("/api/v1/tracks/?q={keyword}&page_size={limit}"),
              QStringLiteral("/v1/tracks/search?query={keyword}&app_name=MVP&limit={limit}"),
              QStringLiteral("/api/query?f=json&search={keyword}&limit={limit}"),
              QStringLiteral("/Items?searchTerm={keyword}&IncludeItemTypes=Audio&Limit={limit}"),
              QStringLiteral("/api/search?q={keyword}&limit={limit}"),
              QStringLiteral("/search?q={keyword}&limit={limit}"),
              QStringLiteral("/ajax/search?keyword={keyword}&limit={limit}")};
    *guesses = {QStringLiteral("/search.php?keyword={keyword}"),
                QStringLiteral("/search.php?searchword={keyword}"),
                QStringLiteral("/search.php?wd={keyword}"),
                QStringLiteral("/search.php?kw={keyword}"),
                QStringLiteral("/search.php?q={keyword}"),
                QStringLiteral("/so.php?wd={keyword}"),
                QStringLiteral("/search?wd={keyword}"),
                QStringLiteral("/search?keyword={keyword}"),
                QStringLiteral("/search?key={keyword}"),
                QStringLiteral("/search/{keyword}.html"),
                QStringLiteral("/so/{keyword}.html")};
}

/// 用户层词条的 key 集合，用于把内置词标成禁用，以及防止重复添加。
struct UserLayer
{
    QSet<QString> disabled;
    QVector<ProbeWords::Entry> words;
};

UserLayer parseUser(const QJsonObject &root)
{
    UserLayer layer;
    for (const QJsonValue &value : root.value(QStringLiteral("disabledBuiltin")).toArray())
        layer.disabled.insert(value.toString().trimmed());
    for (const QJsonValue &value : root.value(QStringLiteral("words")).toArray()) {
        if (!value.isObject())
            continue;
        const QJsonObject object = value.toObject();
        ProbeWords::Group group = ProbeWords::Group::Keyword;
        if (!ProbeWords::groupFromId(object.value(QStringLiteral("group")).toString(), &group))
            continue;
        ProbeWords::Entry entry;
        entry.group = group;
        entry.text = object.value(QStringLiteral("text")).toString();
        entry.type = object.value(QStringLiteral("type")).toString();
        entry.builtin = false;
        entry.enabled = object.value(QStringLiteral("enabled")).toBool(true);
        normalize(&entry);
        if (!entry.text.isEmpty())
            layer.words.append(entry);
    }
    return layer;
}

QVector<ProbeWords::Entry> merge(const QVector<ProbeWords::Entry> &builtin,
                                 const UserLayer &user)
{
    QVector<ProbeWords::Entry> merged = builtin;
    QSet<QString> seen;
    for (const ProbeWords::Entry &entry : merged)
        seen.insert(entry.key());
    for (ProbeWords::Entry &entry : merged) {
        if (user.disabled.contains(entry.key()))
            entry.enabled = false;
    }
    for (ProbeWords::Entry entry : user.words) {
        // 与内置词重名时以内置词为准，避免面板里出现两行一模一样的词。
        if (seen.contains(entry.key()))
            continue;
        seen.insert(entry.key());
        merged.append(entry);
    }
    return merged;
}

} // namespace

QString ProbeWords::groupId(Group group)
{
    switch (group) {
    case Group::HomeWord:
        return QStringLiteral("homeWord");
    case Group::KeywordField:
        return QStringLiteral("keywordField");
    case Group::VideoHomeWord:
        return QStringLiteral("videoHomeWord");
    case Group::VideoPathWord:
        return QStringLiteral("videoPathWord");
    case Group::Keyword:
    default:
        return QStringLiteral("keyword");
    }
}

QString ProbeWords::groupTitle(Group group)
{
    switch (group) {
    case Group::HomeWord:
        return QCoreApplication::translate("ProbeWords", "音乐站特征词");
    case Group::KeywordField:
        return QCoreApplication::translate("ProbeWords", "搜索参数名");
    case Group::VideoHomeWord:
        return QCoreApplication::translate("ProbeWords", "影视站特征词");
    case Group::VideoPathWord:
        return QCoreApplication::translate("ProbeWords", "影视路径特征词");
    case Group::Keyword:
    default:
        return QCoreApplication::translate("ProbeWords", "试搜关联词");
    }
}

bool ProbeWords::groupFromId(const QString &id, Group *group)
{
    const QString key = id.trimmed();
    if (key == QLatin1String("keyword")) {
        *group = Group::Keyword;
        return true;
    }
    if (key == QLatin1String("homeWord")) {
        *group = Group::HomeWord;
        return true;
    }
    if (key == QLatin1String("keywordField")) {
        *group = Group::KeywordField;
        return true;
    }
    if (key == QLatin1String("videoHomeWord")) {
        *group = Group::VideoHomeWord;
        return true;
    }
    if (key == QLatin1String("videoPathWord")) {
        *group = Group::VideoPathWord;
        return true;
    }
    return false;
}

QString ProbeWords::Entry::key() const
{
    return ProbeWords::groupId(group) + QLatin1Char(':') + text;
}

bool ProbeWords::reload(QString *error)
{
    QVector<Entry> builtin;
    QJsonObject root;
    QFile resource(QString::fromLatin1(kBuiltinResource));
    if (resource.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(resource.readAll());
        resource.close();
        if (document.isObject()) {
            root = document.object();
            builtin = parseBuiltin(root);
        } else {
            MVP_LOG_WARNING(lcProbeWords) << "内置探测词典不是有效 JSON，改用代码兜底词表";
        }
    } else {
        MVP_LOG_WARNING(lcProbeWords) << "内置探测词典缺失，改用代码兜底词表";
    }
    if (builtin.isEmpty())
        builtin = fallbackBuiltin();

    g_videoPaths = readPaths(root, "videoPaths");
    g_musicPaths = readPaths(root, "musicPaths");
    g_musicGuesses = readPaths(root, "musicSearchGuesses");
    if (g_videoPaths.isEmpty() || g_musicPaths.isEmpty() || g_musicGuesses.isEmpty()) {
        QStringList video;
        QStringList music;
        QStringList guesses;
        fallbackPaths(&video, &music, &guesses);
        if (g_videoPaths.isEmpty())
            g_videoPaths = video;
        if (g_musicPaths.isEmpty())
            g_musicPaths = music;
        if (g_musicGuesses.isEmpty())
            g_musicGuesses = guesses;
    }

    UserLayer user;
    QFile file(StoragePaths::dataFile(QString::fromLatin1(kUserFileName)));
    if (file.exists()) {
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
            file.close();
            if (document.isObject()) {
                user = parseUser(document.object());
            } else {
                // 用户文件写坏了要能继续用内置词，不能整轮探测因为没有词而失败。
                MVP_LOG_WARNING(lcProbeWords) << "用户探测词典不是有效 JSON，已忽略该文件";
                if (error != nullptr)
                    *error = QCoreApplication::translate(
                        "ProbeWords", "用户词库文件不是有效 JSON，已只使用内置词");
            }
        } else {
            MVP_LOG_WARNING(lcProbeWords) << "用户探测词典无法读取，已只使用内置词";
            if (error != nullptr)
                *error = QCoreApplication::translate("ProbeWords",
                                                     "用户词库文件无法读取，已只使用内置词");
        }
    }

    g_entries = merge(builtin, user);
    g_loaded = true;
    MVP_LOG_INFO(lcProbeWords) << "探测词典已加载，内置" << builtin.size() << "条，用户"
                               << user.words.size() << "条，合计" << g_entries.size() << "条；"
                               << "路径模板：影视" << g_videoPaths.size() << "条、音乐"
                               << g_musicPaths.size() << "条、兜底猜测" << g_musicGuesses.size()
                               << "条";
    return true;
}

QVector<ProbeWords::Entry> ProbeWords::entries()
{
    if (!g_loaded)
        reload();
    return g_entries;
}

QStringList ProbeWords::musicValidationKeywords()
{
    QStringList out;
    for (const Entry &entry : entries()) {
        if (!entry.enabled || entry.group != Group::Keyword)
            continue;
        // 影视词不参与音乐源验证；type 留空按通用处理。
        if (entry.type == QLatin1String("video"))
            continue;
        if (!out.contains(entry.text))
            out.append(entry.text);
    }
    return out;
}

QStringList ProbeWords::homeWords()
{
    QStringList out;
    for (const Entry &entry : entries()) {
        if (entry.enabled && entry.group == Group::HomeWord)
            out.append(entry.text);
    }
    return out;
}

QStringList ProbeWords::keywordFields()
{
    QStringList out;
    for (const Entry &entry : entries()) {
        if (entry.enabled && entry.group == Group::KeywordField)
            out.append(entry.text);
    }
    return out;
}

QStringList ProbeWords::videoHomeWords()
{
    QStringList out;
    for (const Entry &entry : entries()) {
        if (entry.enabled && entry.group == Group::VideoHomeWord)
            out.append(entry.text);
    }
    return out;
}

QStringList ProbeWords::videoPathWords()
{
    QStringList out;
    for (const Entry &entry : entries()) {
        if (entry.enabled && entry.group == Group::VideoPathWord)
            out.append(entry.text);
    }
    return out;
}

QStringList ProbeWords::videoPaths()
{
    if (!g_loaded)
        reload();
    return g_videoPaths;
}

QStringList ProbeWords::musicPaths()
{
    if (!g_loaded)
        reload();
    return g_musicPaths;
}

QStringList ProbeWords::musicSearchGuesses()
{
    if (!g_loaded)
        reload();
    return g_musicGuesses;
}

bool ProbeWords::saveUserConfig(const QVector<Entry> &all, QString *error)
{
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("_comment"),
                QStringLiteral("本文件只保存用户在面板里新增的词与对内置词的禁用名单；"
                               "内置词表随程序发布，不在这里。"));

    QJsonArray disabled;
    QJsonArray words;
    for (const Entry &entry : all) {
        if (entry.builtin) {
            if (!entry.enabled)
                disabled.append(entry.key());
            continue;
        }
        QJsonObject object;
        object.insert(QStringLiteral("group"), groupId(entry.group));
        object.insert(QStringLiteral("text"), entry.text);
        if (entry.group == Group::Keyword)
            object.insert(QStringLiteral("type"), entry.type);
        object.insert(QStringLiteral("enabled"), entry.enabled);
        words.append(object);
    }
    root.insert(QStringLiteral("disabledBuiltin"), disabled);
    root.insert(QStringLiteral("words"), words);

    QDir().mkpath(StoragePaths::dataDir());
    QSaveFile file(StoragePaths::dataFile(QString::fromLatin1(kUserFileName)));
    if (!file.open(QIODevice::WriteOnly)) {
        MVP_LOG_WARNING(lcProbeWords) << "用户探测词典无法写入";
        if (error != nullptr)
            *error = QCoreApplication::translate("ProbeWords", "无法写入用户词库文件");
        return false;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        MVP_LOG_WARNING(lcProbeWords) << "用户探测词典保存失败";
        if (error != nullptr)
            *error = QCoreApplication::translate("ProbeWords", "用户词库文件保存失败");
        return false;
    }
    MVP_LOG_INFO(lcProbeWords) << "用户探测词典已保存，自定义词" << words.size() << "条，禁用内置词"
                               << disabled.size() << "条";
    return reload(error);
}
