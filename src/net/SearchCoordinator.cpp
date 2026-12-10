/// @file SearchCoordinator.cpp
/// @brief 多源并发搜索调度：单源/全局预算、结果归并、失败汇总与取消。
#include "net/SearchCoordinator.h"
#include "util/Logging.h"

#include "net/ConfigSearchProvider.h"
#include "net/ExternalSearchProvider.h"
#include "net/MaccmsWebProvider.h"
#include "net/MusicWebProvider.h"
#include "net/NeteasePlaylistProvider.h"
#include "net/SearchRanker.h"
#include "net/SourceRegistry.h"

#include <QLoggingCategory>
#include <utility>

Q_LOGGING_CATEGORY(lcSearch, "mvp.search")

/// @brief 按源配置类型创建对应的搜索实现。
/// @param config 源配置，kind 决定实现：builtin / external / 可配置 HTTP。
/// @param http 共享 HTTP 客户端。
/// @param parent 父对象，负责生命周期回收。
/// @return 新建的提供者；遇到程序不支持的内置 provider 时返回 nullptr，由调用方跳过。
SearchProviderBase *createSearchProvider(const SourceConfig &config, HttpClient *http,
                                         QObject *parent, SearchIntent intent)
{
    // 歌单发现只在“最新/随机”意图下启用；普通搜索仍然按歌曲接口查。
    if (intent != SearchIntent::Normal && config.mediaType == MediaType::Music
        && config.playlistDiscovery) {
        return new NeteasePlaylistProvider(config, http, intent, parent);
    }
    if (config.kind == QLatin1String("builtin")) {
        // 内置实现在配置里用 provider 区分：网页型影视 / 网页型音乐（内置抓取）
        if (config.provider == QLatin1String("maccms_web"))
            return new MaccmsWebProvider(config, http, parent);
        if (config.provider == QLatin1String("music_web"))
            return new MusicWebProvider(config, http, parent);
        // 内置源如果是程序不认识的 provider（例如历史配置里残留的 bilibili），
        // 返回空指针由调用方跳过，不让它把整次搜索拖崩
        return nullptr;
    }
    if (config.kind == QLatin1String("external"))
        return new ExternalSearchProvider(config, parent);
    return new ConfigSearchProvider(config, http, parent);
}

/// @brief 构造协调器并创建全局预算计时器。
/// @param registry 源注册表，为空时搜索直接返回空结果。
/// @param http 共享 HTTP 客户端。
/// @param parent 父对象。
SearchCoordinator::SearchCoordinator(SourceRegistry *registry, HttpClient *http, QObject *parent)
    : QObject(parent)
    , m_registry(registry)
    , m_http(http)
{
    m_globalTimer = new QTimer(this);
    m_globalTimer->setSingleShot(true);
    connect(m_globalTimer, &QTimer::timeout, this, &SearchCoordinator::onGlobalTimeout);
}

/// @brief 按搜索范围筛选源列表。
/// @param sources 已启用且有效的源。
/// @param scope 全部 / 音乐 / 影视。
/// @return 只保留 mediaType 匹配的源；All 原样返回。
QVector<SourceConfig> sourcesForScope(const QVector<SourceConfig> &sources, SearchScope scope)
{
    if (scope == SearchScope::All)
        return sources;
    const MediaType wanted = scope == SearchScope::Music ? MediaType::Music : MediaType::Video;
    QVector<SourceConfig> result;
    result.reserve(sources.size());
    for (const SourceConfig &config : sources) {
        if (config.mediaType == wanted)
            result.append(config);
    }
    return result;
}

namespace {

/// 影视源是否具备“最新/随机”能力：
/// - 内置网页影视源总能抓列表页；
/// - 配置型苹果 CMS 接口源可用 ac=detail&pg=1；
/// - 外部解析器协议只接受关键词，首版不参与内容发现。
bool videoSourceSupportsDiscovery(const SourceConfig &config)
{
    if (config.mediaType != MediaType::Video)
        return false;
    if (config.kind == QLatin1String("external"))
        return false;
    if (config.kind == QLatin1String("builtin"))
        return config.provider == QLatin1String("maccms_web");
    if (!config.latestUrlTemplate.isEmpty() || !config.randomUrlTemplate.isEmpty())
        return true;
    return config.urlTemplate.contains(QLatin1String("ac=detail"))
           || config.urlTemplate.contains(QLatin1String("provide/vod"));
}

/// 按意图过滤源：音乐只留声明歌单能力且启用的源，影视只留能取最新/随机的源。
/// 普通搜索仍走 sourcesForScope，避免改变既有行为。
QVector<SourceConfig> sourcesForIntent(const QVector<SourceConfig> &sources, SearchScope scope,
                                       SearchIntent intent)
{
    QVector<SourceConfig> result;
    result.reserve(sources.size());
    for (const SourceConfig &config : sources) {
        if (scope == SearchScope::Music && config.mediaType != MediaType::Music)
            continue;
        if (scope == SearchScope::Video && config.mediaType != MediaType::Video)
            continue;
        if (config.mediaType == MediaType::Music) {
            if (intent != SearchIntent::Normal && config.playlistDiscovery)
                result.append(config);
            continue;
        }
        if (videoSourceSupportsDiscovery(config))
            result.append(config);
    }
    return result;
}

} // namespace

/// @brief 发起一次多源搜索。
/// @param keyword 搜索关键词；空串或已有搜索在途时直接返回。
/// @param limitPerSource 每个源的条数上限，<=0 时按 20。
/// @param scope 只搜索该范围的源；默认全部，保持旧调用行为。
/// @note 会清空上一轮分桶并启动全局预算计时器；没有任何匹配源时立即以空结果结束。
void SearchCoordinator::search(const QString &keyword, int limitPerSource, SearchScope scope)
{
    if (m_busy || keyword.trimmed().isEmpty())
        return;
    if (m_registry == nullptr) {
        emit searchSucceeded({}, 0, QStringList());
        emit searchFinished();
        return;
    }

    const QVector<SourceConfig> enabled = m_registry->enabledSources();
    // 只解析一次：标题匹配、词覆盖、意图和降级关键词都从这里取。
    m_query = SearchQuery::parse(keyword);
    if (m_query.intent == SearchIntent::Normal)
        m_queue = sourcesForScope(enabled, scope);
    else
        m_queue = sourcesForIntent(enabled, scope, m_query.intent);

    if (m_queue.isEmpty()) {
        MVP_LOG_WARNING(lcSearch) << "没有启用的搜索源，范围：" << int(scope)
                             << "意图：" << int(m_query.intent);
        QString reason;
        if (m_query.intent == SearchIntent::Latest) {
            reason = tr("（没有可用的最新内容源：请启用影视源，或启用带歌单能力的网易云音乐）");
        } else if (m_query.intent == SearchIntent::Random) {
            reason = tr("（没有可用的随机推荐源：请启用影视源，或启用带歌单能力的网易云音乐）");
        } else if (scope == SearchScope::Music) {
            reason = tr("（没有启用的音乐源，请到系统设置里启用）");
        } else if (scope == SearchScope::Video) {
            reason = tr("（没有启用的影视源，请到系统设置里启用）");
        } else {
            reason = tr("（没有启用任何搜索源，请到系统设置里添加）");
        }
        emit searchSucceeded({}, 0, {reason});
        emit searchFinished();
        return;
    }

    m_busy = true;
    m_keyword = keyword;
    m_limit = limitPerSource > 0 ? limitPerSource : 20;
    m_total = m_queue.size();
    m_done = 0;
    m_nextLaunchIndex = 0;
    m_tasks.clear();
    m_buckets.clear();
    m_buckets.resize(m_total);
    m_bucketFiltered.fill(0, m_total);
    m_errors.fill(QString(), m_total);

    emit searchStarted();
    m_elapsed.start();
    const int budget = globalBudgetForLimit();
    MVP_LOG_INFO(lcSearch) << "并发搜索开始：" << m_total << "个源，关键词" << keyword
                     << "全局预算" << budget << "ms";
    m_globalTimer->start(budget);
    startAll();
}

/// @brief 启动源级并发调度：最多 kMaxActiveSources 个在跑，其余等空位补上。
/// @note 以前一次性实例化并下发全部启用源；源特别多时连接/线程会一次性打满，
///       慢源还会互相抢带宽。这里加 16 路安全上限，普通源数量下行为不变；
///       每个源仍独立计时，总耗时取决于最慢源，不是所有源预算相加。
void SearchCoordinator::startAll()
{
    launchNextSources();
}

/// @brief 从 m_queue 补位启动，直到达到并发上限或没有待启动源。
void SearchCoordinator::launchNextSources()
{
    // 同步完成的源会在 provider->search() 内回调 onProviderFinished；
    // 该回调也会尝试补位，这里用 m_launching 防止递归重入，由外层 while 继续。
    if (m_launching)
        return;
    m_launching = true;

    while (m_busy && m_tasks.size() < kMaxActiveSources
           && m_nextLaunchIndex < m_queue.size()) {
        const int index = m_nextLaunchIndex++;
        if (!startSourceTask(index, m_query.searchKeyword, 0) && m_busy)
            ++m_done;
    }

    m_launching = false;
    if (m_busy && m_tasks.isEmpty() && m_done >= m_total)
        finishSearch();
}

/// @brief 为单个源创建 Provider、计时器和信号连接。
/// @param sourceIndex 源在 m_queue 中的下标。
/// @param keyword 本次发给源的关键词；降级重试时是更短的版本。
/// @param attempt 0=首轮，1=降级重试。
/// @return true 表示已成功下发；false 表示 Provider 不可用或状态已失效。
bool SearchCoordinator::startSourceTask(int sourceIndex, const QString &keyword, int attempt)
{
    if (!m_busy || sourceIndex < 0 || sourceIndex >= m_queue.size())
        return false;

    const SourceConfig &config = m_queue.at(sourceIndex);
    SearchProviderBase *provider = createSearchProvider(config, m_http, this, m_query.intent);
    if (provider == nullptr) {
        // 历史配置里残留的内置源（如已下线的 B站）没有实现类，跳过它并说明原因
        if (sourceIndex < m_errors.size()) {
            m_errors[sourceIndex] =
                QStringLiteral("%1（程序已不支持该内置源，已跳过）").arg(config.name);
        }
        MVP_LOG_WARNING(lcSearch) << "跳过不支持的内置源：" << config.name;
        return false;
    }

    QTimer *timer = new QTimer(this);
    timer->setSingleShot(true);

    SourceTask task;
    task.provider = provider;
    task.timer = timer;
    task.name = config.name;
    task.sourceIndex = sourceIndex;
    task.timeoutMs = timeoutForSource(config);
    task.attempt = attempt;
    m_tasks.append(task);

    connect(provider, &SearchProviderBase::itemsReady, this,
            [this, provider](const QString &sourceId, const QVector<MediaItem> &items,
                             int filtered) {
                Q_UNUSED(sourceId)
                onProviderProgress(provider, items, filtered);
            });
    connect(provider, &SearchProviderBase::finished, this,
            [this, provider](const QString &sourceId, const QVector<MediaItem> &items,
                             int filtered, const QString &error) {
                Q_UNUSED(sourceId)
                onProviderFinished(provider, items, filtered, error);
            });
    connect(timer, &QTimer::timeout, this, [this, provider] { onSourceTimeout(provider); });

    MVP_LOG_INFO(lcSearch) << "启动源：" << task.name << (attempt > 0 ? "（降级重试）" : "")
                     << "预算" << task.timeoutMs << "ms";
    timer->start(task.timeoutMs);
    // 同步完成的源会在这里回调 onProviderFinished；m_launching 让回调不再递归补位。
    // 意图模式不走关键词接口：Provider 自己抓最新/随机列表；普通搜索保持原调用。
    if (m_query.intent == SearchIntent::Latest)
        provider->searchLatest(m_limit);
    else if (m_query.intent == SearchIntent::Random)
        provider->searchRandom(m_limit);
    else
        provider->search(keyword, m_limit);
    return true;
}

/// @brief 返回指定源的单源预算（毫秒）。
int SearchCoordinator::timeoutForSource(const SourceConfig &config) const
{
    return sourceTimeoutMs(config, m_limit);
}

/// @brief 计算单源超时预算。
/// @param config 源配置。
/// @param limitPerSource 每源条数上限。
/// @return 配置了 timeoutMs 时按其值夹到 1..60 秒；否则网页影视源随条数放宽，
///         其他源使用 kSourceTimeoutMs。
int SearchCoordinator::sourceTimeoutMs(const SourceConfig &config, int limitPerSource)
{
    // 配置了超时的源必须真正按配置限时，否则设置界面上的值只是装饰。
    if (config.timeoutMs > 0)
        return qBound(1000, config.timeoutMs, 60000);

    // 网页型影视源每条结果要打详情+播放页；条数调大时给更长的单源预算，
    // 否则 20/30/50 条会在 20 秒处被截断，用户会以为“设置没生效”。
    const bool webVideo = config.kind == QLatin1String("builtin")
                          && config.provider == QLatin1String("maccms_web");
    // 网页型音乐每条结果都要多抓一次详情页，和网页影视同样随条数放宽。
    const bool webMusic = config.kind == QLatin1String("builtin")
                          && config.provider == QLatin1String("music_web");
    const int limit = limitPerSource > 0 ? limitPerSource : 20;
    if (webMusic)
        return qBound(kSourceTimeoutMs, 9000 + limit * 350, 45000);
    return webVideo ? qBound(kSourceTimeoutMs, 12000 + limit * 400, 45000)
                    : kSourceTimeoutMs;
}

/// @brief 计算整次搜索的全局预算，至少覆盖最慢的单源预算。
int SearchCoordinator::globalBudgetForLimit() const
{
    // 总预算至少覆盖最慢的单源配置，否则单源还没到自己的超时就被全局计时截断。
    int budget = qBound(12000, 8000 + m_limit * 500, 45000);
    for (const SourceConfig &config : std::as_const(m_queue))
        budget = qMax(budget, sourceTimeoutMs(config, m_limit));
    return budget;
}

/// @brief 接收单个源的源内快照，覆盖该源槽位并刷新可见结果。
/// @param provider 仍在跑的提供者。
/// @param items 该源“到目前为止”的完整快照，不是增量。
/// @param filtered 该源累计过滤条数。
/// @note 源还在跑时只更新槽位，不增加 m_done；这样首屏不必等最慢详情，
///       仍由 finished/超时决定该源最终完成。
void SearchCoordinator::onProviderProgress(SearchProviderBase *provider,
                                            const QVector<MediaItem> &items, int filtered)
{
    if (!m_busy)
        return;
    const int index = taskIndexFor(provider);
    if (index < 0)
        return;

    const int sourceIndex = m_tasks.at(index).sourceIndex;
    if (sourceIndex >= 0 && sourceIndex < m_buckets.size()) {
        m_buckets[sourceIndex] = items;
        m_bucketFiltered[sourceIndex] = filtered;
    }
    emit searchPartial(mergedItems(), mergedFiltered(), m_done, m_total);
}

/// @brief 按提供者指针查找在途任务下标。
/// @return 任务下标；已超时/取消/完成时返回 -1。
int SearchCoordinator::taskIndexFor(SearchProviderBase *provider) const
{
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).provider == provider)
            return i;
    }
    return -1;
}

/// @brief 处理单源超时：中止该源、记录失败原因并推进进度。
/// @param provider 超时的提供者。
void SearchCoordinator::onSourceTimeout(SearchProviderBase *provider)
{
    const int index = taskIndexFor(provider);
    if (index < 0)
        return; // 已经完成或被取消，迟到的超时不再处理

    const SourceTask task = m_tasks.at(index);
    m_tasks.removeAt(index);
    if (task.timer != nullptr) {
        task.timer->stop();
        task.timer->deleteLater();
    }

    disconnect(provider, nullptr, this, nullptr);
    provider->abort();
    provider->deleteLater();

    if (task.sourceIndex >= 0 && task.sourceIndex < m_errors.size()) {
        m_errors[task.sourceIndex] =
            QStringLiteral("%1（单源超过 %2 秒，已跳过）")
                .arg(task.name)
                .arg(task.timeoutMs / 1000);
    }
    ++m_done;
    // 空出一个并发位就补下一个源；m_launching 期间由外层启动循环继续。
    launchNextSources();

    MVP_LOG_WARNING(lcSearch) << "源超时：" << task.name << "预算" << task.timeoutMs << "ms，累计"
                        << m_done << "/" << m_total;
    emit searchPartial(mergedItems(), mergedFiltered(), m_done, m_total);

    if (!m_launching && m_done >= m_total)
        finishSearch();
}

/// @brief 全局预算用尽：中止全部未完成源、补齐失败原因并结束搜索。
void SearchCoordinator::onGlobalTimeout()
{
    if (!m_busy)
        return;

    const QVector<SourceTask> pending = m_tasks;
    m_tasks.clear();
    // 因为 16 路上限还没轮到的源也要给出失败说明，否则 UI 只看到“源数变少”。
    for (int i = m_nextLaunchIndex; i < m_queue.size(); ++i) {
        if (i >= 0 && i < m_errors.size() && m_errors.at(i).isEmpty()) {
            m_errors[i] = QStringLiteral("%1（整体超过 %2 秒，已跳过）")
                              .arg(m_queue.at(i).name)
                              .arg(globalBudgetForLimit() / 1000);
        }
    }
    m_nextLaunchIndex = m_queue.size();
    for (const SourceTask &task : pending) {
        if (task.sourceIndex >= 0 && task.sourceIndex < m_errors.size()
            && m_errors.at(task.sourceIndex).isEmpty()) {
            m_errors[task.sourceIndex] =
                QStringLiteral("%1（整体超过 %2 秒，已跳过）")
                    .arg(task.name)
                    .arg(globalBudgetForLimit() / 1000);
        }
        if (task.timer != nullptr) {
            task.timer->stop();
            task.timer->deleteLater();
        }
        if (task.provider != nullptr) {
            disconnect(task.provider, nullptr, this, nullptr);
            task.provider->abort();
            task.provider->deleteLater();
        }
    }
    m_done = m_total;
    MVP_LOG_WARNING(lcSearch) << "全局预算用尽，跳过未完成源" << pending.size() << "个";
    emit searchPartial(mergedItems(), mergedFiltered(), m_done, m_total);
    finishSearch();
}

/// @brief 接收单个源的结果，写入对应分桶并推进进度。
/// @param provider 完成的提供者。
/// @param items 该源返回的条目。
/// @param filtered 被该源过滤掉的条数。
/// @param error 该源失败原因，空表示成功。
void SearchCoordinator::onProviderFinished(SearchProviderBase *provider,
                                           const QVector<MediaItem> &items, int filtered,
                                           const QString &error)
{
    const int index = taskIndexFor(provider);
    if (index < 0)
        return; // 超时后已摘掉，或者取消后迟到的 finished

    const SourceTask task = m_tasks.at(index);
    m_tasks.removeAt(index);
    if (task.timer != nullptr) {
        task.timer->stop();
        task.timer->deleteLater();
    }
    provider->deleteLater();

    // 只对“成功但 0 条”的源做一次降级重试：失败源继续重试只会放大等待，
    // 已经返回结果的源也没有必要再打一遍。重试占用同一分桶和同一完成名额，
    // 所以 m_total 不变、m_done 只在最终结束后加一。
    const bool canRetry = m_query.intent == SearchIntent::Normal
                          && task.attempt == 0 && items.isEmpty() && error.isEmpty()
                          && !m_query.retryKeyword.isEmpty();
    if (canRetry) {
        MVP_LOG_INFO(lcSearch) << "源无结果，降级重试：" << task.name
                         << "关键词" << m_query.retryKeyword;
        if (startSourceTask(task.sourceIndex, m_query.retryKeyword, 1))
            return;
    }

    if (task.sourceIndex >= 0 && task.sourceIndex < m_buckets.size()) {
        m_buckets[task.sourceIndex] = items;
        m_bucketFiltered[task.sourceIndex] = filtered;
        m_errors[task.sourceIndex] = error;
    }
    ++m_done;
    launchNextSources();

    MVP_LOG_INFO(lcSearch) << "源完成：" << task.name << items.size() << "条，过滤" << filtered
                     << "条，累计" << m_done << "/" << m_total << "用时"
                     << m_elapsed.elapsed() << "ms";
    emit searchPartial(mergedItems(), mergedFiltered(), m_done, m_total);

    if (!m_launching && m_done >= m_total)
        finishSearch();
}

/// @brief 合并各源结果，补品质后按“音乐/影视 + 相关性”排序去重。
/// @return 排序后的条目列表；分数相同保持源配置顺序，避免网络返回先后影响顺序。
/// @note 以前按源分桶直接拼接，用户看到的是“源顺序”，标题完全匹配的结果可能
///       被排到第二个源的最后；现在在协调器出口统一排序，所有 UI/调用方一致。
QVector<MediaItem> SearchCoordinator::mergedItems() const
{
    QVector<MediaItem> all;
    for (const QVector<MediaItem> &bucket : m_buckets)
        all += bucket;
    // 各源字段差异很大：影视站有 vod_remarks、音乐源多数没有独立品质字段。
    // 统一在合并出口补一次推断，搜索结果品质栏不会长期空着；品质也是排序同分时的依据。
    for (MediaItem &item : all) {
        if (item.quality.isEmpty()) {
            item.quality = inferQuality(item.title + QLatin1Char(' ') + item.description
                                        + QLatin1Char(' ') + item.url.toString(),
                                        item.type);
        }
        // 音乐源大多不返回码率字段；给一个“标准”兜底，品质栏才不会整列空着。
        if (item.quality.isEmpty() && item.type == MediaType::Music)
            item.quality = QStringLiteral("标准");
    }
    // 统一出口排序：先按类型分组（音乐在前、影视在后），再按关键词相关性。
    // 同 identity 跨源重复时保留分数/品质更好的那条，而不是首个源先到先得。
    return SearchRanker::rankAndDedupe(all, m_query);
}

/// @brief 汇总各源被过滤掉的条数。
int SearchCoordinator::mergedFiltered() const
{
    int total = 0;
    for (int filtered : m_bucketFiltered)
        total += filtered;
    return total;
}

/// @brief 返回所有非空的源失败说明，供界面提示。
QStringList SearchCoordinator::failedSources() const
{
    QStringList failed;
    for (const QString &error : m_errors) {
        if (!error.isEmpty())
            failed.append(error);
    }
    return failed;
}

/// @brief 结束本轮搜索：停全局计时、归并结果并发出 succeeded/finished。
void SearchCoordinator::finishSearch()
{
    if (!m_busy)
        return;

    if (m_globalTimer != nullptr)
        m_globalTimer->stop();
    m_busy = false;
    const QVector<MediaItem> items = mergedItems();
    const int filtered = mergedFiltered();
    const QStringList failed = failedSources();

    // 源级诊断按最终结果分桶统计：有结果优先，其次失败，剩下就是空结果。
    // 这样“10 个源只回来 2 条”时，用户能看出是源没命中还是源直接失败了。
    int hitSources = 0;
    int emptySources = 0;
    int failedSourceCount = 0;
    for (int i = 0; i < m_total; ++i) {
        const bool hasItems = i < m_buckets.size() && !m_buckets.at(i).isEmpty();
        const bool hasError = i < m_errors.size() && !m_errors.at(i).isEmpty();
        if (hasItems)
            ++hitSources;
        else if (hasError)
            ++failedSourceCount;
        else
            ++emptySources;
    }
    const qint64 elapsedMs = m_elapsed.elapsed();
    MVP_LOG_INFO(lcSearch) << "搜索完成：" << items.size() << "条，过滤" << filtered
                     << "条，失败源" << failed << "，命中源" << hitSources << "/" << m_total
                     << "，总用时" << elapsedMs << "ms";
    emit searchDiagnostics(hitSources, emptySources, failedSourceCount, m_total, elapsedMs);
    emit searchSucceeded(items, filtered, failed);
    emit searchFinished();
}

/// @brief 取消本轮搜索：中止所有在途源，并发出空结果让界面清掉半成品。
/// @note 没有在途搜索时直接返回，避免误清已经展示的结果。
void SearchCoordinator::cancel()
{
    // 没有在途请求时不要发空结果：调用方可能只是收尾，空信号会把已经
    // 展示的搜索结果清掉。
    if (!m_busy)
        return;
    if (m_globalTimer != nullptr)
        m_globalTimer->stop();
    const QVector<SourceTask> tasks = m_tasks;
    m_tasks.clear();
    for (const SourceTask &task : tasks) {
        if (task.timer != nullptr) {
            task.timer->stop();
            task.timer->deleteLater();
        }
        if (task.provider != nullptr) {
            disconnect(task.provider, nullptr, this, nullptr);
            task.provider->abort();
            task.provider->deleteLater();
        }
    }

    m_busy = false;
    m_launching = false;
    m_done = 0;
    m_total = 0;
    m_nextLaunchIndex = 0;
    m_buckets.clear();
    m_bucketFiltered.clear();
    m_errors.clear();
    // 取消后必须发一个空的结果信号，让搜索面板把已经追加的条目清掉；
    // 只发 searchFinished 会让部分结果留在 UI 上，看起来像搜索成功了一半。
    emit searchSucceeded(QVector<MediaItem>(), 0, QStringList());
    emit searchFinished();
}
