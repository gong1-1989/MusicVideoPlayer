/// @file LyricsText.cpp
/// @brief 歌词原始载荷的 JSON 拆包与文本解码实现。
#include "lyrics/LyricsText.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {

/// @brief 从网易云风格的 JSON 响应中提取 LRC 文本。
/// @return 依次取 lrc（原文）、klyric（卡拉 OK）、tlyric（翻译），
///         都不存在或为空时返回空字符串。
QString extractJsonLyric(const QByteArray &payload)
{
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        return QString();

    const QJsonObject root = doc.object();
    const QString main =
        root.value(QStringLiteral("lrc")).toObject().value(QStringLiteral("lyric")).toString();
    if (!main.trimmed().isEmpty())
        return main;

    const QString karaoke =
        root.value(QStringLiteral("klyric")).toObject().value(QStringLiteral("lyric")).toString();
    if (!karaoke.trimmed().isEmpty())
        return karaoke;

    return root.value(QStringLiteral("tlyric")).toObject().value(QStringLiteral("lyric")).toString();
}

} // namespace

namespace LyricsText {

QString fromPayload(const QByteArray &payload)
{
    if (payload.isEmpty())
        return QString();
    if (payload.trimmed().startsWith('{'))
        return extractJsonLyric(payload);
    return LrcParser::decode(payload);
}

QVector<LrcLine> parsePayload(const QByteArray &payload)
{
    const QString text = fromPayload(payload);
    if (text.trimmed().isEmpty())
        return {};
    return LrcParser::parse(text);
}

} // namespace LyricsText
