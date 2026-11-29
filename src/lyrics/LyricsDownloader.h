#ifndef LYRICSDOWNLOADER_H
#define LYRICSDOWNLOADER_H

#include "media/MediaItem.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QVector>

class HttpClient;
class QNetworkReply;

/// 下载完成后的歌词旁车抓取器：只负责取歌词、校验有效行并把文本交给界面层，
/// 不直接弹窗，也不修改音频下载任务状态。
/// 与播放页的 LyricsService 分离，避免批量下载时多个请求互相 cancel。
class LyricsDownloader : public QObject
{
    Q_OBJECT

public:
    explicit LyricsDownloader(HttpClient *http, QObject *parent = nullptr);
    ~LyricsDownloader() override;

    /// 音频最终落盘后调用。只接受音乐且 lyricUrl 非空的条目。
    void enqueue(const MediaItem &item, const QString &audioPath);

    /// 丢弃排队和进行中的歌词请求；用于退出或测试清理。
    void clear();

    /// 音频同目录、同 basename 的 .lrc 路径；audioPath 为空时返回空。
    static QString sidecarPathFor(const QString &audioPath);

    /// 原子写入 UTF-8 歌词文本；失败时 error 带系统错误说明。
    static bool writeLyricsFile(const QString &targetPath, const QString &text,
                                QString *error = nullptr);

    /// 判断原始响应是否包含可显示的时间轴歌词行。
    static bool hasPlayableLyrics(const QByteArray &payload);

signals:
    /// 已取得有效歌词文本；界面层负责冲突询问与最终落盘。
    void lyricsFetched(const MediaItem &item, const QString &targetPath, const QString &text);
    /// 请求失败、响应超限或本地歌词读取失败；音频下载已经成功，不受影响。
    void lyricsFailed(const MediaItem &item, const QString &message);

private:
    struct Pending
    {
        MediaItem item;
        QString audioPath;
    };

    void pump();
    void startLocal(const Pending &pending);
    void finishReply(QNetworkReply *reply);
    void deliver(const Pending &pending, const QByteArray &payload);

    HttpClient *m_http = nullptr;
    QVector<Pending> m_queue;
    QHash<QNetworkReply *, Pending> m_active;
    bool m_pumping = false;
};

#endif // LYRICSDOWNLOADER_H
