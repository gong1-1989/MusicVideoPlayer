/// @file LogTail.cpp
/// @brief 日志尾读与过滤实现；所有读取都按 UTF-8 解码。
#include "util/LogTail.h"
#include "util/Logging.h"

#include <QFile>
#include <QFileInfo>

namespace {

/// @brief 从当前位置读取一个方括号字段。
/// @param pos 输入输出：字段起点；成功后移到字段后的空格之后。
bool readBracket(const QString &line, int *pos, QString *value)
{
    const int start = line.indexOf(QLatin1Char('['), *pos);
    if (start < 0)
        return false;
    const int end = line.indexOf(QLatin1Char(']'), start + 1);
    if (end < 0)
        return false;
    *value = line.mid(start + 1, end - start - 1).trimmed();
    *pos = end + 1;
    while (*pos < line.size() && line.at(*pos).isSpace())
        ++(*pos);
    return true;
}

/// @brief 把已读取的字节切成完整行；不完整的末行留在文件里下次再读。
QStringList splitCompleteLines(const QByteArray &data)
{
    QStringList lines;
    const int lastNewline = data.lastIndexOf('\n');
    if (lastNewline < 0)
        return lines;
    const QString text = QString::fromUtf8(data.constData(), lastNewline);
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        if (!line.isEmpty())
            lines.append(line);
    }
    return lines;
}

} // namespace

namespace LogTail {

ParsedLine parseLine(const QString &line)
{
    ParsedLine parsed;
    const int firstBracket = line.indexOf(QLatin1Char('['));
    if (firstBracket <= 0)
        return parsed;
    parsed.timestamp = line.left(firstBracket).trimmed();

    int pos = firstBracket;
    if (!readBracket(line, &pos, &parsed.level)
        || !readBracket(line, &pos, &parsed.thread)
        || !readBracket(line, &pos, &parsed.module)
        || !readBracket(line, &pos, &parsed.source)) {
        return parsed;
    }
    parsed.message = line.mid(pos).trimmed();
    parsed.parsed = true;
    return parsed;
}

bool matches(const QString &line, const Filter &filter)
{
    const ParsedLine parsed = parseLine(line);
    if (!parsed.parsed) {
        // 未按本项目格式记录的行没有级别/模块可判，只允许关键词命中；
        // 一旦用户按级别或模块筛选，就把这类行排除，避免造成“级别全是空”的假象。
        if (!filter.level.isEmpty() || !filter.module.isEmpty())
            return false;
        const QString keyword = filter.keyword.trimmed();
        return keyword.isEmpty() || line.contains(keyword, Qt::CaseInsensitive);
    }

    if (!filter.level.isEmpty() && parsed.level != filter.level)
        return false;
    if (!filter.module.isEmpty() && parsed.module != filter.module)
        return false;
    const QString keyword = filter.keyword.trimmed();
    if (!keyword.isEmpty() && !line.contains(keyword, Qt::CaseInsensitive))
        return false;
    return true;
}

bool readTail(const QString &path, qint64 maxBytes, int maxLines, QStringList *lines,
              qint64 *endOffset, QString *error)
{
    if (lines == nullptr || endOffset == nullptr)
        return false;
    lines->clear();
    *endOffset = 0;

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr)
            *error = QStringLiteral("无法读取日志文件：%1").arg(path);
        MVP_LOG_WARNING(lcApp) << "日志尾读无法打开文件" << path;
        return false;
    }

    const qint64 size = file.size();
    const qint64 start = qMax<qint64>(0, size - qMax<qint64>(1, maxBytes));
    if (!file.seek(start)) {
        if (error != nullptr)
            *error = QStringLiteral("无法定位日志文件：%1").arg(path);
        MVP_LOG_WARNING(lcApp) << "日志尾读无法定位文件" << path;
        return false;
    }
    const QByteArray data = file.read(maxBytes);
    file.close();

    QByteArray complete = data;
    int prefixBytes = 0;
    if (start > 0) {
        // 从文件中间开始时，第一行可能被截断；丢掉它，只从下一行开始。
        const int firstNewline = complete.indexOf('\n');
        if (firstNewline < 0) {
            if (error != nullptr)
                *error = QStringLiteral("日志文件过大且没有完整行可读");
            return false;
        }
        prefixBytes = firstNewline + 1;
        complete.remove(0, prefixBytes);
    }

    const int lastNewline = complete.lastIndexOf('\n');
    if (lastNewline < 0) {
        *endOffset = start + prefixBytes;
        return true;
    }
    const int consumed = prefixBytes + lastNewline + 1;
    QStringList parsedLines = splitCompleteLines(data.mid(prefixBytes, lastNewline + 1));
    if (maxLines > 0 && parsedLines.size() > maxLines)
        parsedLines = parsedLines.mid(parsedLines.size() - maxLines);
    *lines = parsedLines;
    *endOffset = start + consumed;
    return true;
}

bool readChunk(const QString &path, qint64 *offset, qint64 maxBytes,
               QStringList *lines, QString *error)
{
    if (offset == nullptr || lines == nullptr)
        return false;
    lines->clear();

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr)
            *error = QStringLiteral("无法读取日志文件：%1").arg(path);
        return false;
    }

    const qint64 size = file.size();
    if (*offset < 0 || *offset > size) {
        // 日志被清空或替换，重新从当前文件开头读取。
        *offset = 0;
    }
    if (!file.seek(*offset)) {
        if (error != nullptr)
            *error = QStringLiteral("无法定位日志文件：%1").arg(path);
        return false;
    }
    const QByteArray data = file.read(maxBytes);
    file.close();

    const int lastNewline = data.lastIndexOf('\n');
    if (lastNewline < 0)
        return true;

    QStringList parsedLines = splitCompleteLines(data.left(lastNewline + 1));
    *offset += lastNewline + 1;
    *lines = parsedLines;
    return true;
}

} // namespace LogTail
