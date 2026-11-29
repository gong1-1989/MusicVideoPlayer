#ifndef LYRICSTEXT_H
#define LYRICSTEXT_H

#include "lyrics/LrcParser.h"

#include <QByteArray>
#include <QString>
#include <QVector>

/// 歌词载荷的纯函数解析入口：在线接口既可能返回 JSON 包裹，也可能直接
/// 返回 LRC 正文。播放和下载共用同一套拆分/解码规则，避免两处判断分叉。
namespace LyricsText {

/// 从原始响应体取完整 LRC 文本；JSON 按网易云风格取 lrc/klyric/tlyric。
/// 返回文本保留时间轴与元信息，可直接写 .lrc 文件。
QString fromPayload(const QByteArray &payload);

/// 把原始响应体解析成时间轴行；没有有效歌词行时返回空数组。
QVector<LrcLine> parsePayload(const QByteArray &payload);

} // namespace LyricsText

#endif // LYRICSTEXT_H
