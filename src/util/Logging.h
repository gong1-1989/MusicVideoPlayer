#ifndef LOGGING_H
#define LOGGING_H

#include <QDateTime>
#include <QDebug>
#include <QLoggingCategory>
#include <QString>

/// 全项目统一的日志入口。
///
/// 设计目标：
/// 1. 级别、模块、线程、动作和原因使用中文；URL、路径、协议等标识保留原样；
/// 2. 每条项目日志都带“源码文件:行号 函数名”；
/// 3. 每次启动一个独立文件，目录内最多保留 10 个日志文件；
/// 4. 单实例锁失败的第二实例只写 stderr，避免并发写同一个文件。
namespace Logging {

enum class Level {
    Debug = 0,
    Info = 1,
    Warning = 2,
    Error = 3,
    Fatal = 4,
};

struct Record
{
    QDateTime timestamp;
    Level level = Level::Info;
    QString category;
    QString file;
    int line = 0;
    QString function;
    QString thread;
    QString message;
};

/// 把 Qt 级别映射成中文级别名。
QString levelName(Level level);

/// 把日志分类映射成中文模块名；未知分类归入“其他”。
QString moduleName(const QString &category);

/// 把“文件、行号、函数”格式化成稳定的位置字段。
QString sourceLocation(const QString &file, int line, const QString &function);

/// 把一条记录格式化成最终文本；不含末尾换行。
QString formatRecord(const Record &record);

/// 当前线程中文名；主线程、流转线程、音频分析线程使用固定名称。
QString currentThreadName();

/// 全局最低级别与分类开关同时满足时返回 true。
bool enabled(Level level, const QLoggingCategory &category);

/// 安装 Qt 消息处理器；默认只写 stderr，不打开文件。
void install();

/// 单实例锁成功后创建本次启动的日志文件，并清理旧文件。
/// @param preferredDir 程序目录下的 log 目录。
/// @param fallbackDir 程序目录不可写时的备用目录。
/// @return 成功打开日志文件返回 true。
bool attachFile(const QString &preferredDir, const QString &fallbackDir);

/// 当前日志文件绝对路径；未打开时为空。
QString currentLogPath();

/// 把缓冲日志落盘。
void flush();

/// 设置全局最低级别；供启动参数或环境变量使用。
void setMinimumLevel(Level level);
Level minimumLevel();

/// 返回本进程保留策略的日志文件名，便于测试和会话头展示。
QString sessionFileName(const QDateTime &timestamp, qint64 processId);

/// 清理日志目录：只处理本项目日志，保留最新 keep 个，当前文件永不删除。
/// @return 实际删除的文件数；目录不可用时返回 -1。
int pruneOldLogs(const QString &directory, int keep, const QString &currentPath);

} // namespace Logging

Q_DECLARE_LOGGING_CATEGORY(lcApp)

/// 日志宏在调用点捕获文件、行号和函数名；release 构建也不会丢位置。
#define MVP_LOG_DEBUG(category)                                                       \
    for (bool mvp_log_once = ::Logging::enabled(::Logging::Level::Debug, (category)()); \
         mvp_log_once; mvp_log_once = false)                                          \
        QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO, (category)().categoryName()).debug()

#define MVP_LOG_INFO(category)                                                        \
    for (bool mvp_log_once = ::Logging::enabled(::Logging::Level::Info, (category)());  \
         mvp_log_once; mvp_log_once = false)                                         \
        QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO, (category)().categoryName()).info()

#define MVP_LOG_WARNING(category)                                                     \
    for (bool mvp_log_once = ::Logging::enabled(::Logging::Level::Warning, (category)()); \
         mvp_log_once; mvp_log_once = false)                                         \
        QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO, (category)().categoryName()).warning()

#define MVP_LOG_ERROR(category)                                                       \
    for (bool mvp_log_once = ::Logging::enabled(::Logging::Level::Error, (category)()); \
         mvp_log_once; mvp_log_once = false)                                         \
        QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO, (category)().categoryName()).critical()

#define MVP_LOG_FATAL(category)                                                       \
    QMessageLogger(__FILE__, __LINE__, Q_FUNC_INFO, (category)().categoryName()).fatal()

#endif // LOGGING_H
