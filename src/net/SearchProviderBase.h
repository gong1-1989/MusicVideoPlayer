#ifndef SEARCHPROVIDERBASE_H
#define SEARCHPROVIDERBASE_H

#include "media/MediaItem.h"

#include <QObject>
#include <QVector>

/// 所有搜索源的共同契约：三种实现（配置化 / 内置 / 外部解析器）都继承它，
/// 上层只认这一个信号，不关心底层怎么拿到数据。
class SearchProviderBase : public QObject
{
    Q_OBJECT

public:
    explicit SearchProviderBase(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

    virtual void search(const QString &keyword, int limit) = 0;

    /// 最新内容：影视源抓更新时间排序的列表，音乐源抓最新歌单。
    /// 默认实现明确报“不支持”，由协调器汇总到源诊断，而不是静默返回空。
    virtual void searchLatest(int limit)
    {
        Q_UNUSED(limit)
        emit finished(QString(), {}, 0, tr("该源不支持最新内容"));
    }

    /// 随机推荐：影视源随机抽推荐作品，音乐源随机抽热门歌单。
    virtual void searchRandom(int limit)
    {
        Q_UNUSED(limit)
        emit finished(QString(), {}, 0, tr("该源不支持随机推荐"));
    }

    /// 协调器判定超时/取消时调用：中止在途请求或子进程，不再发 finished。
    virtual void abort() {}

signals:
    /// 源内增量：items 是“到目前为止”的完整快照，不是增量追加。
    /// 协调器用快照覆盖该源的结果槽，最终 finished 仍会再发一次完整结果。
    void itemsReady(const QString &sourceId, const QVector<MediaItem> &items, int filtered);

    /// error 为空表示成功；失败时 items 为空
    void finished(const QString &sourceId, const QVector<MediaItem> &items, int filtered,
                  const QString &error);
};

#endif // SEARCHPROVIDERBASE_H
