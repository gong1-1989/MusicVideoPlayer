/// @file DownloadChunkCopy.cpp
/// @brief 下载任务的分块搬运循环（种子复制 / 播放缓存复制 / 成品发布）。
/// @note 从 DownloadManager.cpp 拆出来单独成翻译单元：这段逻辑本身够长，
///       和队列、状态存储放在一起会让单文件超过三千行，改动时定位成本很高。
///       注意它依赖 DownloadManager 的私有成员，是同一个类的成员函数定义，
///       不是新类，行为与原实现完全一致。

#include "download/DownloadManager.h"
#include "cache/MediaCache.h"
#include "download/DownloadPaths.h"
#include "download/DownloadTask.h"
#include "media/MediaItem.h"
#include "storage/StoragePaths.h"
#include "util/Logging.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTimer>

void DownloadManager::copyChunks()
{
    if (m_shuttingDown) {
        if (m_chunkCopyTimer != nullptr)
            m_chunkCopyTimer->stop();
        return;
    }
    if (m_chunkCopies.isEmpty()) {
        if (m_chunkCopyTimer != nullptr)
            m_chunkCopyTimer->stop();
        return;
    }

    constexpr qint64 kChunk = 4 * 1024 * 1024;

    auto failSeedCopy = [this](const QString &id) {
        const int jobIndex = indexOf(id);
        cancelChunkCopy(id, ChunkCopyKind::Seed, true);
        if (jobIndex >= 0) {
            DownloadJob &job = m_jobs[jobIndex];
            job.seedSourcePath.clear();
            job.seedBytes = 0;
            job.bytesReceived = 0;
            job.segmentIndex = 0;
            job.message = tr("播放缓存复制失败，改为网络下载");
            scheduleSave();
            scheduleNotify();
        }
        QTimer::singleShot(0, this, [this, id] {
            if (!m_shuttingDown)
                startJob(id);
        });
    };

    auto failCacheCopy = [this](const QString &id, const QString &message) {
        const int jobIndex = indexOf(id);
        const QString targetPath = jobIndex >= 0 ? m_jobs.at(jobIndex).filePath : QString();
        cancelChunkCopy(id, ChunkCopyKind::Cache, true);
        if (jobIndex >= 0)
            finishJob(id, targetPath, false, message);
    };

    auto failPublishCopy = [this](const QString &id, const QString &finalPath,
                                  const QString &message) {
        cancelChunkCopy(id, ChunkCopyKind::Publish, true);
        finishJob(id, finalPath, false, message);
    };

    auto finishSeedCopy = [this](const QString &id) {
        const int jobIndex = indexOf(id);
        // 成功结束时保留暂存半成品，只关闭句柄并移除状态。
        cancelChunkCopy(id, ChunkCopyKind::Seed, false);
        if (jobIndex < 0)
            return;
        DownloadJob &job = m_jobs[jobIndex];
        job.bytesReceived = job.seedBytes;
        job.segmentIndex = job.seedSegmentIndex;
        job.hlsFingerprint = job.seedFingerprint;
        job.message = job.hls
            ? tr("已复用播放缓存 %1 个分片，继续网络下载").arg(job.segmentIndex)
            : tr("已复用播放缓存已下载部分，继续网络下载");
        // 种子已落到暂存区，后续重启直接用暂存字节和指纹续传，
        // 不再重复复制。播放缓存正文路径保留到成功后再清理。
        job.seedSourcePath.clear();
        job.seedBytes = 0;
        job.seedSegmentIndex = 0;
        scheduleSave();
        scheduleNotify();
        QTimer::singleShot(0, this, [this, id] {
            if (!m_shuttingDown)
                startJob(id);
        });
    };

    auto finishCacheCopy = [this](const QString &id, QFile *source, QFile *target) {
        const int index = indexOf(id);
        if (index < 0) {
            cancelChunkCopy(id, ChunkCopyKind::Cache, true);
            return;
        }
        DownloadJob &job = m_jobs[index];
        if (!target->flush()) {
            const QString error = target->errorString();
            const QString targetPath = job.filePath;
            cancelChunkCopy(id, ChunkCopyKind::Cache, true);
            finishJob(id, targetPath, false, tr("刷新下载文件失败：%1").arg(error));
            return;
        }
        const QString partial = target->fileName();
        target->close();
        source->close();
        cancelChunkCopy(id, ChunkCopyKind::Cache, false);

        // 复制期间播放缓存可能被播放器/清理逻辑截断或删除。read 到 EOF
        // 只表示“没有更多字节”，不表示源文件还是启动时那么长；不校验
        // 长度会把半截缓存当成完整下载发布出去。
        const qint64 copiedSize = QFileInfo(partial).size();
        if (job.bytesTotal > 0 && copiedSize != job.bytesTotal) {
            QFile::remove(partial);
            finishJob(id, job.filePath, false,
                      tr("播放缓存复制不完整（%1/%2 字节）")
                          .arg(copiedSize)
                          .arg(job.bytesTotal));
            return;
        }

        if (!job.stagingPath.isEmpty()) {
            // 影视 HLS 的完整播放缓存先落到暂存区，再统一发布到下载目录；
            // 中途退出时下载目录里不会出现 .mvpdownload 半成品。
            const QString stagedPath = job.stagingPath;
            // 上一次复制其实已经写完暂存文件，但发布失败/退出被记为失败时，
            // 暂存文件会留在原地。Windows 的 rename 不会覆盖已有目标，直接
            // 重试会一直失败并把刚复制好的 .mvpdownload 删掉；先移除旧的
            // 暂存文件，再接入这次完整复制结果。
            if (QFileInfo::exists(stagedPath) && !QFile::remove(stagedPath)) {
                QFile::remove(partial);
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法替换旧暂存文件"));
                return;
            }
            if (!QFile::rename(partial, stagedPath)) {
                QFile::remove(partial);
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法写入暂存文件"));
                return;
            }
            QString published;
            if (publishStagedFile(id, stagedPath, &published))
                finishJob(id, published, true, tr("下载完成（来自播放缓存）"));
            else
                finishJob(id, job.filePath, false,
                          tr("缓存复制完成，但无法写入下载目录"));
            return;
        }

        QString finalPath = job.filePath;
        // 复制期间用户或其他任务可能占用了目标名；先重新分配唯一名，
        // 不能因为一次 rename 冲突就把已经复制好的数据删除。
        if (QFileInfo::exists(finalPath) || isPathReserved(finalPath, job.id)) {
            const QFileInfo info(finalPath);
            const QString reserved =
                reserveFilePath(info.absolutePath(), info.fileName(), job.id);
            if (!reserved.isEmpty())
                finalPath = reserved;
            job.filePath = finalPath;
        }
        if (!QFile::rename(partial, finalPath)) {
            // 可能是路径竞争或权限/磁盘错误。再尝试一次唯一名；仍失败才清理。
            const QFileInfo info(finalPath);
            const QString retryPath =
                reserveFilePath(info.absolutePath(), info.fileName(), job.id);
            if (!retryPath.isEmpty() && retryPath != finalPath
                && QFile::rename(partial, retryPath)) {
                finalPath = retryPath;
                job.filePath = finalPath;
            } else {
                QFile::remove(partial);
                finishJob(id, finalPath, false, tr("缓存复制完成，但无法写入目标文件"));
                return;
            }
        }
        job.filePath = finalPath;
        finishJob(id, finalPath, true, tr("下载完成（来自播放缓存）"));
    };

    auto finishPublishCopy = [this](const QString &id, QFile *source, QFile *target) {
        const auto it = m_chunkCopies.constFind(id);
        if (it == m_chunkCopies.constEnd()
            || it->kind != ChunkCopyKind::Publish) {
            return;
        }
        const QString finalPath = it->finalPath;
        const QString stagingDir = it->stagingDir;
        const QString pendingMessage = it->pendingMessage;
        const QString targetPath = target->fileName();
        const QString sourcePath = source->fileName();
        if (!target->flush()) {
            const QString error = target->errorString();
            cancelChunkCopy(id, ChunkCopyKind::Publish, true);
            finishJob(id, finalPath, false, tr("刷新下载文件失败：%1").arg(error));
            return;
        }
        target->close();
        source->close();
        cancelChunkCopy(id, ChunkCopyKind::Publish, false);

        if (QFileInfo(targetPath).size() != QFileInfo(sourcePath).size()
            || !QFile::rename(targetPath, finalPath)) {
            QFile::remove(targetPath);
            finishJob(id, finalPath, false, tr("无法写入下载目录"));
            return;
        }
        QFile::remove(sourcePath);
        if (!stagingDir.isEmpty())
            QDir(stagingDir).removeRecursively();
        const int index = indexOf(id);
        if (index >= 0) {
            DownloadJob &job = m_jobs[index];
            job.stagingPath.clear();
            job.filePath = finalPath;
        }
        finishJob(id, finalPath, true,
                  pendingMessage.isEmpty() ? tr("下载完成") : pendingMessage);
    };

    const QStringList ids = m_chunkCopies.keys();
    bool changed = false;
    for (const QString &id : ids) {
        auto it = m_chunkCopies.find(id);
        if (it == m_chunkCopies.end())
            continue;
        ChunkCopy &copy = it.value();
        const int index = indexOf(id);
        if (copy.source == nullptr || copy.target == nullptr || index < 0) {
            cancelChunkCopy(id, copy.kind, true);
            continue;
        }

        const qint64 want =
            copy.kind == ChunkCopyKind::Seed ? qMin(kChunk, copy.remaining) : kChunk;
        const QByteArray chunk = copy.source->read(want);
        if (chunk.isEmpty()) {
            const bool sourceError = copy.source->error() != QFileDevice::NoError;
            const bool targetError = copy.target->error() != QFileDevice::NoError;
            if (sourceError || targetError) {
                const QString error = sourceError ? copy.source->errorString()
                                                  : copy.target->errorString();
                if (copy.kind == ChunkCopyKind::Seed) {
                    failSeedCopy(id);
                } else if (copy.kind == ChunkCopyKind::Cache) {
                    failCacheCopy(id, tr("读取播放缓存失败：%1").arg(error));
                } else {
                    failPublishCopy(id, copy.finalPath,
                                    tr("写入下载目录失败：%1").arg(error));
                }
                continue;
            }

            if (copy.kind == ChunkCopyKind::Seed) {
                failSeedCopy(id);
            } else if (copy.kind == ChunkCopyKind::Cache) {
                finishCacheCopy(id, copy.source, copy.target);
                changed = true;
            } else {
                finishPublishCopy(id, copy.source, copy.target);
                changed = true;
            }
            continue;
        }

        if (copy.kind == ChunkCopyKind::Seed && chunk.size() != want) {
            failSeedCopy(id);
            continue;
        }
        if (copy.target->write(chunk) != chunk.size()) {
            const QString error = copy.target->errorString();
            if (copy.kind == ChunkCopyKind::Seed) {
                failSeedCopy(id);
            } else if (copy.kind == ChunkCopyKind::Cache) {
                failCacheCopy(id, tr("写入下载文件失败：%1").arg(error));
            } else {
                failPublishCopy(id, copy.finalPath,
                                tr("写入下载目录失败：%1").arg(error));
            }
            continue;
        }

        if (copy.kind == ChunkCopyKind::Seed) {
            copy.remaining -= chunk.size();
            m_jobs[index].bytesReceived += chunk.size();
            if (copy.remaining <= 0)
                finishSeedCopy(id);
        } else if (copy.kind == ChunkCopyKind::Cache) {
            m_jobs[index].bytesReceived += chunk.size();
            changed = true;
        } else {
            changed = true;
        }
    }
    if (changed) {
        scheduleSave();
        scheduleNotify();
    }
    if (m_chunkCopies.isEmpty() && m_chunkCopyTimer != nullptr)
        m_chunkCopyTimer->stop();
}
