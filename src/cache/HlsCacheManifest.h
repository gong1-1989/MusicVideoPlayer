#ifndef HLSCACHEMANIFEST_H
#define HLSCACHEMANIFEST_H

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUrl>

/// HLS 缓存用的最小清单解析。
///
/// 与播放代理的 HlsPlaylist 不同，这里需要保留主列表的码率/音轨分组，
/// 并识别“整段视频就是一个 MP4、分片只是 EXT-X-BYTERANGE”的列表，
/// 让缓存可以按普通 MP4 Range 下载，而不是发 101 个分片请求。
namespace HlsCacheManifest {

struct Variant
{
    QUrl url;
    int bandwidth = 0;
    QString audioGroup;
    /// 该变体关联的字幕组；与 SubtitleRendition::groupId 对应。
    QString subtitleGroup;
    QString resolution;
    QString codecs;
};

struct AudioRendition
{
    QUrl url;
    QString groupId;
    QString name;
    bool isDefault = false;
};

struct SubtitleRendition
{
    QUrl url;
    QString groupId;
    QString name;
    /// BCP-47/ISO 639 语言标签，可空。
    QString language;
    bool isDefault = false;
    bool forced = false;
};

struct Master
{
    QList<Variant> variants;
    QList<AudioRendition> audioRenditions;
    QList<SubtitleRendition> subtitleRenditions;
    /// 主列表的 SESSION-KEY 原始行；子列表不重复写 KEY 时要靠它解密。
    QStringList sessionKeyLines;
    bool encrypted = false;
};

/// 解析主播放列表。正文没有 #EXT-X-STREAM-INF 时返回 false（不是主列表）。
bool parseMaster(const QByteArray &body, const QUrl &baseUrl, Master *out,
                 QString *error = nullptr);

struct MediaTrack
{
    bool valid = false;
    bool hasEndList = false;
    bool isVod = false;
    int segmentCount = 0;
    /// 媒体列表里出现非 NONE 的 EXT-X-KEY/SESSION-KEY。
    bool encrypted = false;
    /// 所有分片都指向同一个 URL，且每个分片都有 EXT-X-BYTERANGE。
    /// 此时整个媒体文件本身就是可直接 Range 下载的 MP4。
    bool singleFile = false;
    QUrl singleFileUrl;
    /// 列表是 fMP4 分片（EXT-X-MAP 或 .m4s/.m4f 分片）。
    /// 分片索引必须按 MP4 类型回给播放器，不能一律标成 MPEG-TS。
    bool fragmentedMp4 = false;
    /// 与 DownloadTask 续传校验同一算法的分片结构指纹。空表示当前列表
    /// 无法按严格规则解析，完成轨道不能按“分片数 + 文件长度”直接复用。
    QString fingerprint;
};

/// 解析媒体播放列表。不是带 #EXTINF 的媒体列表时 valid=false。
bool parseMediaTrack(const QByteArray &body, const QUrl &baseUrl, MediaTrack *out,
                     QString *error = nullptr);

/// 按下载任务的严格规则重算媒体列表分片指纹。
/// @param sessionKeyLines 主列表里的 SESSION-KEY 行，可空。
/// @param sessionKeyBaseUrl SESSION-KEY 相对地址的解析基准，通常为主列表地址。
/// @return 与 DownloadTask 同值；严格解析失败或列表不合法时返回空。
QString mediaFingerprint(const QByteArray &body, const QUrl &playlistUrl,
                         const QStringList &sessionKeyLines,
                         const QUrl &sessionKeyBaseUrl);

/// 两个地址只比较协议/host/端口/path，忽略会过期的查询串。
bool sameUrlIgnoringQuery(const QUrl &a, const QUrl &b);

} // namespace HlsCacheManifest

#endif // HLSCACHEMANIFEST_H
