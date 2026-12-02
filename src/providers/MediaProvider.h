#ifndef MEDIAPROVIDER_H
#define MEDIAPROVIDER_H

#include "media/MediaItem.h"

#include <QHash>
#include <QString>
#include <QUrl>
#include <QVector>

#include <functional>
#include <memory>

/// 元数据查询输入。只描述用户当前条目，不包含任何本机路径或凭据。
struct MediaMetadataRequest
{
    MediaType mediaType = MediaType::Music;
    QString title;
    QString artist;
    int year = 0;
    QUrl webUrl;
};

/// 元数据查询结果。字段保持最小集合，扩展字段放 extra，避免接口随站点增加。
struct MediaMetadataResult
{
    QString title;
    QString artist;
    QString album;
    int year = 0;
    QString posterUrl;
    QString description;
    QHash<QString, QString> extra;
};

/// 字幕候选。url 由 Provider 自己保证可播放/可下载，调用方不再二次拼接。
struct SubtitleTrack
{
    QString id;
    QString label;
    QString language;
    QUrl url;
    bool forced = false;
};

/// 元数据 Provider 插件接口。实现可以是本地规则、远端 API 或用户脚本；
/// 接口层不关心实现方式，只约定异步回调且同一请求只回调一次。
class MetadataProvider
{
public:
    using Callback = std::function<void(bool ok, MediaMetadataResult result,
                                        const QString &error)>;

    virtual ~MetadataProvider() = default;
    virtual QString id() const = 0;
    virtual QString displayName() const = 0;
    virtual bool supports(MediaType mediaType) const = 0;
    virtual void fetchMetadata(const MediaMetadataRequest &request,
                               Callback callback) = 0;
};

/// 字幕 Provider 插件接口。返回空列表表示没有匹配字幕，不是错误。
class SubtitleProvider
{
public:
    using Callback = std::function<void(bool ok, QVector<SubtitleTrack> tracks,
                                        const QString &error)>;

    virtual ~SubtitleProvider() = default;
    virtual QString id() const = 0;
    virtual QString displayName() const = 0;
    virtual bool supports(MediaType mediaType) const = 0;
    virtual void findSubtitles(const MediaMetadataRequest &request,
                               Callback callback) = 0;
};

/// 进程内 Provider 注册表。插件入口只保留注册/查询，不绑定任何具体实现或
/// 界面；后续接入插件市场或用户脚本时复用同一套 id 约束。
class ProviderRegistry
{
public:
    using MetadataProviderPtr = std::shared_ptr<MetadataProvider>;
    using SubtitleProviderPtr = std::shared_ptr<SubtitleProvider>;

    static ProviderRegistry &instance();

    /// id 为空或重复时拒绝注册，避免同名插件互相覆盖。
    bool registerMetadataProvider(MetadataProviderPtr provider);
    bool registerSubtitleProvider(SubtitleProviderPtr provider);

    MetadataProviderPtr metadataProvider(const QString &id) const;
    SubtitleProviderPtr subtitleProvider(const QString &id) const;

    QVector<QString> metadataProviderIds() const;
    QVector<QString> subtitleProviderIds() const;

    /// 测试或插件热重载时清空；正常运行时不需要调用。
    void clear();

private:
    ProviderRegistry() = default;

    QHash<QString, MetadataProviderPtr> m_metadataProviders;
    QHash<QString, SubtitleProviderPtr> m_subtitleProviders;
};

#endif // MEDIAPROVIDER_H
