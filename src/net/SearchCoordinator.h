#ifndef SEARCHCOORDINATOR_H
#define SEARCHCOORDINATOR_H

#include "media/MediaItem.h"
#include "net/SearchQuery.h"
#include "net/SourceConfig.h"

#include <QElapsedTimer>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVector>

class SearchProviderBase;
class HttpClient;
class SourceRegistry;

/// 按源的 kind 创建对应实现：内置 / 外部解析器 / 配置驱动。
/// intent 非 Normal 时，具备歌单能力的音乐源改用网易云歌单发现实现。
SearchProviderBase *createSearchProvider(const SourceConfig &config, HttpClient *http,
                                         QObject *parent,
                                         SearchIntent intent = SearchIntent::Normal);

/// 搜索范围：决定这次请求下发到哪些已启用源。
/// 只在发起搜索时生效，不影响结果列表里的类型筛选。
enum class SearchScope {
    All,   ///< 全部已启用源
    Music, ///< 只搜 mediaType=music 的源
    Video  ///< 只搜 mediaType=video 的源
};

/// 按搜索范围筛掉不匹配的源；纯函数，便于单测。
QVector<SourceConfig> sourcesForScope(const QVector<SourceConfig> &sources, SearchScope scope);

/// 并发跑所有启用源，按“音乐/影视分组 + 相关性”合并结果；单个源失败/超时不影响其它源。
class SearchCoordinator : public QObject
{
    Q_OBJECT

public:
    SearchCoordinator(SourceRegistry *registry, HttpClient *http, QObject *parent = nullptr);

    /// @param scope 只把匹配的源加入队列；All 保持现有“全部启用源”行为。
    void search(const QString &keyword, int limitPerSource, SearchScope scope = SearchScope::All);
    void cancel();
    bool isBusy() const { return m_busy; }

    /// 单源预算：timeoutMs>0 时所有源类型都按配置值，0 时按源类型/条数自动分配。
    static int sourceTimeoutMs(const SourceConfig &config, int limitPerSource);

signals:
    void searchStarted();
    /// 每完成一个源就增量刷新，慢源不会把首屏拖到全部结束才出现
    void searchPartial(const QVector<MediaItem> &items, int filtered, int done, int total);
    /// 最终源级诊断：有多少源真正出了结果、多少源空结果、多少源失败，以及总耗时。
    /// 与 searchSucceeded 分开发，避免改动既有结果信号和调用方签名。
    void searchDiagnostics(int hitSources, int emptySources, int failedSources, int totalSources,
                           qint64 elapsedMs);
    void searchSucceeded(const QVector<MediaItem> &items, int filtered,
                         const QStringList &failedSources);
    void searchFinished();

private:
    struct SourceTask
    {
        SearchProviderBase *provider = nullptr;
        QTimer *timer = nullptr;
        QString name;
        int sourceIndex = -1;
        int timeoutMs = 0;
        /// 0=首轮；1=空结果后的降级重试。每个源最多重试一次。
        int attempt = 0;
    };

    void startAll();
    /// 最多同时跑 kMaxActiveSources 个源；源再多也只补位，不会一次把连接打满
    void launchNextSources();
    /// 为指定源创建 Provider、计时器和信号；返回 false 表示该源无法启动。
    bool startSourceTask(int sourceIndex, const QString &keyword, int attempt);
    void finishSearch();
    void onGlobalTimeout();
    void onProviderFinished(SearchProviderBase *provider, const QVector<MediaItem> &items,
                            int filtered, const QString &error);
    void onProviderProgress(SearchProviderBase *provider, const QVector<MediaItem> &items,
                            int filtered);
    void onSourceTimeout(SearchProviderBase *provider);
    int timeoutForSource(const SourceConfig &config) const;
    int globalBudgetForLimit() const;
    QVector<MediaItem> mergedItems() const;
    int mergedFiltered() const;
    QStringList failedSources() const;
    int taskIndexFor(SearchProviderBase *provider) const;

    SourceRegistry *m_registry;
    HttpClient *m_http;

    QVector<SourceConfig> m_queue;
    QVector<SourceTask> m_tasks;
    QVector<QVector<MediaItem>> m_buckets;
    QVector<int> m_bucketFiltered;
    QVector<QString> m_errors;

    QString m_keyword;
    /// 关键词只解析一次；增量合并和最终排序复用同一份结果，避免两套规则。
    SearchQuery m_query;
    int m_limit = 20;
    int m_total = 0;
    int m_done = 0;
    /// 下一个待启动源在 m_queue 里的下标；已启动/已跳过的都算推进
    int m_nextLaunchIndex = 0;
    bool m_busy = false;
    /// 正在批量启动：同步完成的源不能提前收尾，否则后面的源还没发出去
    bool m_launching = false;
    QElapsedTimer m_elapsed;
    QTimer *m_globalTimer = nullptr;

    static constexpr int kSourceTimeoutMs = 20000;
    /// 16 路是安全上限：普通 10 来个源仍全部并发，源特别多时避免连接/线程一次性打满
    static constexpr int kMaxActiveSources = 16;
};

#endif // SEARCHCOORDINATOR_H
