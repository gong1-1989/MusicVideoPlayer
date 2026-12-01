/// @file DiagnosticPackage.h
/// @brief 把日志、崩溃记录、脱敏设置与运行摘要打成一个诊断包。
/// @note 只做文件收集和 ZIP 写入，不读取播放器内部状态；调用方负责把
///       已脱敏的 QJsonObject 传进来，避免诊断包意外带走直链或凭据。
#ifndef DIAGNOSTICPACKAGE_H
#define DIAGNOSTICPACKAGE_H

#include <QJsonObject>
#include <QString>
#include <QStringList>

/// @brief 导出一份诊断包。
/// @param targetPath 目标 .zip 路径。
/// @param logDir 日志目录；收集最新的若干份 .log。
/// @param crashDirs 崩溃目录（程序目录和用户目录可能各有一份）。
/// @param summary 版本、系统、时间等摘要。
/// @param settings 已脱敏的设置快照。
/// @param playback 当前播放摘要。
/// @param cache 缓存摘要。
/// @param error 失败原因；成功时保持为空。
bool exportDiagnosticPackage(const QString &targetPath, const QString &logDir,
                             const QStringList &crashDirs, const QJsonObject &summary,
                             const QJsonObject &settings, const QJsonObject &playback,
                             const QJsonObject &cache, QString *error);

#endif // DIAGNOSTICPACKAGE_H
