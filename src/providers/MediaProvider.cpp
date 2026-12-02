/// @file MediaProvider.cpp
/// @brief 元数据/字幕 Provider 注册表实现。
#include "providers/MediaProvider.h"

#include "util/Logging.h"

#include <algorithm>

Q_LOGGING_CATEGORY(lcProviders, "mvp.providers")

/// @brief 全局注册表单例。只在主线程注册和查询，不加锁。
ProviderRegistry &ProviderRegistry::instance()
{
    static ProviderRegistry registry;
    return registry;
}

/// @brief 注册元数据 Provider；重复 id 或空 id 拒绝。
bool ProviderRegistry::registerMetadataProvider(MetadataProviderPtr provider)
{
    if (!provider) {
        MVP_LOG_WARNING(lcProviders) << "拒绝注册空元数据 Provider";
        return false;
    }
    const QString providerId = provider->id().trimmed();
    if (providerId.isEmpty()) {
        MVP_LOG_WARNING(lcProviders) << "拒绝注册缺少 id 的元数据 Provider";
        return false;
    }
    if (m_metadataProviders.contains(providerId)) {
        MVP_LOG_WARNING(lcProviders) << "元数据 Provider id 重复，拒绝注册"
                                     << providerId;
        return false;
    }
    m_metadataProviders.insert(providerId, provider);
    MVP_LOG_INFO(lcProviders) << "注册元数据 Provider" << providerId
                              << provider->displayName();
    return true;
}

/// @brief 注册字幕 Provider；重复 id 或空 id 拒绝。
bool ProviderRegistry::registerSubtitleProvider(SubtitleProviderPtr provider)
{
    if (!provider) {
        MVP_LOG_WARNING(lcProviders) << "拒绝注册空字幕 Provider";
        return false;
    }
    const QString providerId = provider->id().trimmed();
    if (providerId.isEmpty()) {
        MVP_LOG_WARNING(lcProviders) << "拒绝注册缺少 id 的字幕 Provider";
        return false;
    }
    if (m_subtitleProviders.contains(providerId)) {
        MVP_LOG_WARNING(lcProviders) << "字幕 Provider id 重复，拒绝注册"
                                     << providerId;
        return false;
    }
    m_subtitleProviders.insert(providerId, provider);
    MVP_LOG_INFO(lcProviders) << "注册字幕 Provider" << providerId
                              << provider->displayName();
    return true;
}

ProviderRegistry::MetadataProviderPtr
ProviderRegistry::metadataProvider(const QString &id) const
{
    return m_metadataProviders.value(id);
}

ProviderRegistry::SubtitleProviderPtr
ProviderRegistry::subtitleProvider(const QString &id) const
{
    return m_subtitleProviders.value(id);
}

/// @brief 返回排序后的 id 列表，便于界面稳定展示。
QVector<QString> ProviderRegistry::metadataProviderIds() const
{
    QVector<QString> ids;
    ids.reserve(m_metadataProviders.size());
    for (auto it = m_metadataProviders.cbegin(); it != m_metadataProviders.cend(); ++it)
        ids.append(it.key());
    std::sort(ids.begin(), ids.end());
    return ids;
}

QVector<QString> ProviderRegistry::subtitleProviderIds() const
{
    QVector<QString> ids;
    ids.reserve(m_subtitleProviders.size());
    for (auto it = m_subtitleProviders.cbegin(); it != m_subtitleProviders.cend(); ++it)
        ids.append(it.key());
    std::sort(ids.begin(), ids.end());
    return ids;
}

void ProviderRegistry::clear()
{
    MVP_LOG_INFO(lcProviders) << "清空 Provider 注册表，元数据"
                              << m_metadataProviders.size() << "字幕"
                              << m_subtitleProviders.size();
    m_metadataProviders.clear();
    m_subtitleProviders.clear();
}
