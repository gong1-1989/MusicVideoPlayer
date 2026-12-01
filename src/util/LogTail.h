/// @file LogTail.h
/// @brief 诊断面板使用的日志尾读、行解析与过滤工具。
/// @note 不依赖 GUI，便于单元测试；只读当前日志文件，不改变日志系统状态。
#ifndef LOGTAIL_H
#define LOGTAIL_H

#include <QString>
#include <QStringList>

namespace LogTail {

/// 一条格式化日志的字段；格式无效时 parsed 为 false。
struct ParsedLine
{
    bool parsed = false;
    QString timestamp;
    QString level;
    QString thread;
    QString module;
    QString source;
    QString message;
};

/// 过滤条件：空字段表示不限制；关键字不区分大小写。
struct Filter
{
    QString level;
    QString module;
    QString keyword;
};

/// 解析 Logging::formatRecord() 产生的固定格式：
/// 时间 [级别] [线程] [模块] [源码位置] 消息。
ParsedLine parseLine(const QString &line);

/// 判断日志行是否满足过滤条件。
bool matches(const QString &line, const Filter &filter);

/// 读取文件末尾的若干行，用于面板首次打开。
/// @param maxBytes 最多读取的字节数，避免一次性把大日志读进内存。
/// @param maxLines 最多保留的行数。
/// @param endOffset 输出下一次增量读取的起始偏移（只停在完整行末尾）。
/// @return 读取成功返回 true；文件不存在或不可读时返回 false。
bool readTail(const QString &path, qint64 maxBytes, int maxLines, QStringList *lines,
              qint64 *endOffset, QString *error);

/// 从 offset 开始读取新增内容，供定时器跟随日志末尾。
/// @note 只消费到最后一个换行符，避免把写入中的半行拆成两条。
bool readChunk(const QString &path, qint64 *offset, qint64 maxBytes,
               QStringList *lines, QString *error);

} // namespace LogTail

#endif // LOGTAIL_H
