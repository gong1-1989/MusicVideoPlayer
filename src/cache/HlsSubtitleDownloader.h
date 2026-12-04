#ifndef HLSSUBTITLEDOWNLOADER_H
#define HLSSUBTITLEDOWNLOADER_H

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <functional>

class HttpClient;
class QNetworkReply;

/// HLS 独立字幕轨下载器。
///
/// 支持两种来源：
/// - `TYPE=SUBTITLES` 指向的 WebVTT 媒体列表：逐段下载并按
///   `X-TIMESTAMP-MAP` 归一成一条完整 VTT；
/// - 直接指向 `.vtt`/`.srt` 的地址：原样落盘。
///
/// 字幕不是主内容，任何失败都交由调用方降级为“无字幕继续合成”，
/// 不在这里抛出会中止视频/音频下载的异常。
class HlsSubtitleDownloader : public QObject
{
    Q_OBJECT

public:
    explicit HlsSubtitleDownloader(HttpClient *http, QObject *parent = nullptr);

    /// 开始下载。outputPath 是最终字幕文件路径，父目录不存在时会创建。
    void start(const QUrl &subtitleUrl, const QHash<QString, QString> &headers,
               const QUrl &sourceOrigin, const QString &outputPath);
    void cancel();

    /// 把多条 WebVTT 分片合并成一条完整 VTT，供单元测试直接调用。
    /// 每个分片可以带自己的 `X-TIMESTAMP-MAP`；函数会按映射偏移所有 cue。
    static QString mergeVttSegments(const QStringList &segments, QString *error = nullptr);

signals:
    void finished(bool success, const QString &outputPath, const QString &error);

private:
    using BodyCallback =
        std::function<void(const QByteArray &body, const QUrl &finalUrl, const QString &error)>;

    void fetchBody(const QUrl &url, const QByteArray &range, const BodyCallback &callback);
    void handleFirstResponse(const QByteArray &body, const QUrl &finalUrl,
                             const QString &error);
    void fetchNextSegment();
    void finishWithBody(const QByteArray &body);
    void fail(const QString &message);
    void writeMerged(const QString &text);
    /// 以原子写方式落盘字幕正文；open、短写或 commit 失败都返回 false。
    bool storeBody(const QByteArray &body, QString *error);

    HttpClient *m_http = nullptr;
    QString m_outputPath;
    QHash<QString, QString> m_headers;
    QUrl m_sourceOrigin;
    QUrl m_playlistUrl;
    QList<QUrl> m_segments;
    QList<QByteArray> m_segmentRanges;
    QList<QString> m_segmentBodies;
    int m_nextSegment = 0;
    qint64 m_generation = 0;
    bool m_active = false;
    QPointer<QNetworkReply> m_reply;
};

#endif // HLSSUBTITLEDOWNLOADER_H
