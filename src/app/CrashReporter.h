/// @file CrashReporter.h
/// @brief 原生崩溃现场记录：无日志退出时保留异常码、模块位置和 minidump。
#pragma once

namespace CrashReporter {

/// 安装进程级崩溃记录器；必须在 QApplication 构造前调用。
/// 仅 Windows 生效，其他平台为空实现。
void install();

} // namespace CrashReporter
