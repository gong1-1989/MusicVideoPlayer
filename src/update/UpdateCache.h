/// @file UpdateCache.h
/// @brief 更新缓存目录的统计与清理：下载包、旧版本目录、回退备份和更新日志。
#pragma once

#include <QString>

namespace UpdateCache {

/// @brief 统计 Data/update 当前占用字节数（下载包 + 回退备份 + 日志）。
qint64 bytes();

/// @brief 统计下载包与残留文件占用（不含 backup/ 下的回退备份）。
qint64 packageBytes();

/// @brief 统计 backup/ 下回退备份占用（保留用于回退，不属于可清理的下载缓存）。
qint64 backupBytes();

/// @brief 是否存在更新助手留下的 inprogress.txt（说明上次安装未收尾）。
/// @note 该标记存在时，回退备份和 job.txt 是恢复半安装状态的唯一依据，
///       所有清理入口都必须跳过，不能按普通缓存删除。
bool hasInterruptedUpdate();

/// @brief 清理下载包与残留：删除所有版本包目录、job.txt 和更新日志。
/// @return 实际释放的字节数；存在未完成更新标记时返回 0，不删除任何文件。
/// @note 不碰 backup/：回退备份由更新助手独占管理（安装时保留一份、回退时消费），
///       主程序只读不写。用户要删备份走 removeBackups() 的显式入口。
///       保留更新助手副本、recover 副本和 inprogress.txt。
qint64 clearPackages();

/// @brief 删除全部回退备份（backup/ 整个目录），仅由设置页「删除回退备份」调用。
/// @return 实际释放的字节数；存在未完成更新标记时返回 0。
qint64 removeBackups();

/// @brief 启动兜底：删除比当前版本旧的下载包目录，保留当前/更新版本。
/// @param currentVersion 当前运行版本，如 "x.y.z"。
/// @return 删除的目录数。
int removeObsoleteVersions(const QString &currentVersion);

/// @brief 当前可用于回退的备份目录名（`版本-时间戳`）；没有返回空串。
/// @note 备份由更新助手独占管理，安装成功时只保留最新一份；这里按目录名
///       倒序取第一个。半安装状态下备份是恢复依据，不对外暴露。
QString latestBackupName();

/// @brief latestBackupName() 对应的版本号；没有备份返回空串。
QString latestBackupVersion();

/// @brief 删除残留的 *.part、job.txt 和旧的 recover 助手副本。
/// @return 删除的文件数。
int removeStaleFiles();

} // namespace UpdateCache
