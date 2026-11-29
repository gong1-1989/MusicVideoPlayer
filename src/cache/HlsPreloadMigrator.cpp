#include "cache/HlsPreloadMigrator.h"

#include "net/HttpClient.h"
#include "stream/StreamRange.h"
#include "util/HeaderPolicy.h"
#include "util/Logging.h"

#include <QLoggingCategory>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <algorithm>
#include <utility>

Q_LOGGING_CATEGORY(lcHlsPreloadMigrator, "mvp.hls.cache")

namespace {
constexpr int kMigrationConcurrency = 3;
}

HlsPreloadMigrator::HlsPreloadMigrator(HttpClient *http, QList<QUrl> segmentUrls, int prefixCount,
                                       qint64 expectedBytes, const QString &trackPath,
                                       const QByteArray &contentType,
                                       const QHash<QString, QString> &headers, const QUrl &origin,
                                       Callback callback, QObject *parent)
    : QObject(parent)
    , m_http(http)
    , m_urls(std::move(segmentUrls))
    , m_prefixCount(prefixCount)
    , m_expectedBytes(expectedBytes)
    , m_trackPath(trackPath)
    , m_contentType(contentType)
    , m_headers(headers)
    , m_origin(origin)
    , m_callback(std::move(callback))
{
}

HlsPreloadMigrator::~HlsPreloadMigrator()
{
    abort();
}

void HlsPreloadMigrator::start()
{
    if (m_done || m_aborted)
        return;
    if (m_http == nullptr || m_prefixCount <= 0 || m_prefixCount > m_urls.size()
        || m_expectedBytes <= 0 || m_trackPath.isEmpty()) {
        fail(tr("旧缓存迁移参数不完整"));
        return;
    }
    MVP_LOG_INFO(lcHlsPreloadMigrator) << "开始迁移旧 HLS 预加载缓存" << m_trackPath
                                       << m_prefixCount << m_expectedBytes;
    m_sizes = QList<qint64>(m_prefixCount, -1);
    fetchNext();
}

void HlsPreloadMigrator::abort()
{
    if (m_done && m_replies.isEmpty() && m_inFlight.isEmpty())
        return;
    MVP_LOG_DEBUG(lcHlsPreloadMigrator) << "中止旧 HLS 预加载缓存迁移" << m_trackPath;
    m_aborted = true;
    m_done = true;
    // 先摘表再 abort：abort() 会同步发 finished，回调里可能再次修改
    // m_inFlight；直接遍历原容器会导致迭代器失效。
    const QList<QPointer<QNetworkReply>> replies = m_replies;
    const QList<QPointer<QNetworkReply>> inFlight = m_inFlight;
    m_replies.clear();
    m_inFlight.clear();
    for (const QPointer<QNetworkReply> &reply : replies) {
        if (!reply.isNull()) {
            reply->abort();
            reply->deleteLater();
        }
    }
    for (const QPointer<QNetworkReply> &reply : inFlight) {
        if (!reply.isNull()) {
            reply->abort();
            reply->deleteLater();
        }
    }
    m_active = 0;
}

void HlsPreloadMigrator::fetchNext()
{
    while (!m_done && !m_aborted && m_active < kMigrationConcurrency
           && m_nextIndex < m_prefixCount) {
        const int index = m_nextIndex++;
        const QUrl url = m_urls.at(index);
        if (!url.isValid()) {
            fail(tr("旧缓存迁移遇到无效分片地址"));
            return;
        }
        QPointer<HlsPreloadMigrator> self(this);
        const QHash<QString, QString> headers =
            HeaderPolicy::sanitizedForTarget(url, m_headers, m_origin);
        // HttpClient::stream 是异步接口；onCreated 在每一跳请求创建后回调，
        // 用它登记在途 reply，取消时才能主动 abort，而不是等迟到响应。
        // 先占用并发槽位，回调 onReply 再递减，避免同步/异步实现差异漏记。
        ++m_active;
        m_http->stream(
            url, QByteArrayLiteral("bytes=0-0"), headers,
            [self, index](QNetworkReply *ready) {
                // 迁移器可能已经在切换条目/取消时销毁。此时没有任何对象会
                // 接收这条迟到的响应，必须由回调自己中止并释放 reply；
                // 否则共享 HttpClient 会一直持有它直到进程退出，反复取消
                // 迁移就会累积未释放的连接与缓冲。
                if (self.isNull()) {
                    if (ready != nullptr) {
                        ready->abort();
                        ready->deleteLater();
                    }
                    return;
                }
                for (int i = self->m_inFlight.size() - 1; i >= 0; --i) {
                    if (self->m_inFlight.at(i).data() == ready)
                        self->m_inFlight.removeAt(i);
                }
                self->onReply(ready, index);
            },
            m_origin,
            [self](QNetworkReply *created) {
                if (!self.isNull() && created != nullptr)
                    self->m_inFlight.append(created);
            });
    }
}

void HlsPreloadMigrator::onReply(QNetworkReply *reply, int index)
{
    if (m_active > 0)
        --m_active;
    if (m_done || m_aborted || reply == nullptr) {
        if (reply != nullptr) {
            reply->abort();
            reply->deleteLater();
        } else if (!m_done && !m_aborted) {
            fail(tr("旧缓存迁移探测请求被拒绝"));
        }
        return;
    }
    m_replies.append(reply);
    if (!HttpClient::isHttpSuccess(reply)) {
        fail(tr("旧缓存迁移探测失败：%1").arg(HttpClient::describeError(reply)));
        reply->deleteLater();
        return;
    }

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    qint64 total = -1;
    if (status == 206) {
        qint64 start = -1;
        qint64 end = -1;
        if (!StreamRange::parseContentRange(reply->rawHeader(QByteArrayLiteral("Content-Range")),
                                            &start, &end, &total)
            || start != 0 || end != 0 || total <= 0) {
            fail(tr("旧缓存迁移无法取得分片准确长度（Content-Range 无效）"));
            reply->deleteLater();
            return;
        }
    } else if (status == 200) {
        // 源站忽略 Range 时只要 Content-Length 仍然准确；有压缩编码的长度
        // 不是落盘长度，不能用。
        const QByteArray encoding = reply->rawHeader(QByteArrayLiteral("Content-Encoding"));
        if (!encoding.isEmpty() && encoding.compare("identity", Qt::CaseInsensitive) != 0) {
            fail(tr("旧缓存迁移遇到压缩响应，无法取得落盘长度"));
            reply->deleteLater();
            return;
        }
        const QVariant length = reply->header(QNetworkRequest::ContentLengthHeader);
        if (!length.isValid()) {
            fail(tr("旧缓存迁移无法取得分片长度"));
            reply->deleteLater();
            return;
        }
        total = length.toLongLong();
        if (total <= 0) {
            fail(tr("旧缓存迁移得到无效分片长度"));
            reply->deleteLater();
            return;
        }
    } else {
        fail(tr("旧缓存迁移返回异常状态码：%1").arg(status));
        reply->deleteLater();
        return;
    }

    // 只要响应头，不读取正文；避免为了迁移把旧分片再下一遍。
    reply->abort();
    reply->deleteLater();
    if (index < 0 || index >= m_sizes.size()) {
        fail(tr("旧缓存迁移索引越界"));
        return;
    }
    m_sizes[index] = total;
    fetchNext();

    for (qint64 size : std::as_const(m_sizes)) {
        if (size <= 0)
            return;
    }
    finish();
}

void HlsPreloadMigrator::fail(const QString &error)
{
    if (m_done)
        return;
    m_done = true;
    MVP_LOG_WARNING(lcHlsPreloadMigrator) << "旧 HLS 预加载缓存迁移失败" << error
                                          << m_trackPath;
    const QList<QPointer<QNetworkReply>> replies = m_replies;
    const QList<QPointer<QNetworkReply>> inFlight = m_inFlight;
    m_replies.clear();
    m_inFlight.clear();
    for (const QPointer<QNetworkReply> &reply : replies) {
        if (!reply.isNull()) {
            reply->abort();
            reply->deleteLater();
        }
    }
    for (const QPointer<QNetworkReply> &reply : inFlight) {
        if (!reply.isNull()) {
            reply->abort();
            reply->deleteLater();
        }
    }
    m_active = 0;
    if (!m_aborted && m_callback)
        m_callback(false, {}, error);
}

void HlsPreloadMigrator::finish()
{
    if (m_done)
        return;
    m_done = true;
    // 探测成功时 reply 已 deleteLater，但 QPointer 条目仍占着列表；
    // 迁移结束后立即释放，避免长列表跟随对象一起留在内存里。
    m_replies.clear();
    m_inFlight.clear();
    m_active = 0;

    qint64 offset = 0;
    QList<HlsPreloadEntry> entries;
    entries.reserve(m_prefixCount);
    for (int i = 0; i < m_prefixCount; ++i) {
        const qint64 size = m_sizes.at(i);
        HlsPreloadEntry entry;
        entry.url = m_urls.at(i);
        entry.filePath = m_trackPath;
        entry.offset = offset;
        entry.size = size;
        entry.contentType = m_contentType;
        entries.append(entry);
        offset += size;
    }
    if (offset != m_expectedBytes) {
        const QString message = tr("旧缓存迁移长度不一致：分片累计 %1，续传记录 %2")
                                    .arg(offset)
                                    .arg(m_expectedBytes);
        MVP_LOG_WARNING(lcHlsPreloadMigrator) << "旧缓存迁移长度不一致" << offset
                                              << m_expectedBytes << m_trackPath;
        if (m_callback)
            m_callback(false, {}, message);
        return;
    }
    MVP_LOG_INFO(lcHlsPreloadMigrator) << "旧 HLS 预加载缓存迁移完成" << m_trackPath
                                       << entries.size() << offset;
    if (m_callback)
        m_callback(true, entries, QString());
}
