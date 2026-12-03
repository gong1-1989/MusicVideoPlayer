#ifndef MEDIAREMUX_H
#define MEDIAREMUX_H

#include <QObject>
#include <QString>

class QProcess;

/// 调用随程序安装的 FFmpeg，把 HLS 合并后的 TS 无损转封装成 MP4。
/// 只做 `-c copy`，不重新编码；失败时调用方保留原 TS。
class MediaRemux : public QObject
{
    Q_OBJECT

public:
    explicit MediaRemux(QObject *parent = nullptr);

    /// 优先使用程序目录 ffmpeg/ffmpeg.exe，其次 PATH；测试可用 MVP_FFMPEG_PATH 覆盖。
    static QString ffmpegExecutable();
    static bool isAvailable();

    void remuxToMp4(const QString &inputPath, const QString &outputPath);
    /// 独立音轨：视频、音频各一个输入，只做 `-c copy`。
    /// audioPath 为空时等价于单输入版本。
    void remuxToMp4(const QString &videoPath, const QString &audioPath,
                    const QString &outputPath);
    /// 视频/音频/字幕三输入；字幕转成 MP4 `mov_text` 软字幕流，音视频仍 copy。
    /// subtitlePath 为空时等价于双轨版本；subtitleLanguage 写轨道语言标签。
    void remuxToMp4(const QString &videoPath, const QString &audioPath,
                    const QString &subtitlePath, const QString &subtitleLanguage,
                    const QString &outputPath);
    /// 用户移除任务/程序清理时终止正在运行的 FFmpeg，不再发 finished
    void cancel();
    /// 当前 `.mvpremux` 临时路径；用于调用方在取消后补清残留。
    QString tempFilePath() const { return m_tempPath; }

signals:
    void finished(bool success, const QString &outputPath, const QString &error);

private:
    QProcess *m_process = nullptr;
    QString m_tempPath;
    bool m_timedOut = false;
};

#endif // MEDIAREMUX_H
