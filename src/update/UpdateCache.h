/// @file UpdateCache.h
/// @brief 更新缓存目录的统计与清理：下载包、旧版本目录、回退备份和更新日志。
#pragma once

#include <QString>

namespace UpdateCache {

/// @brief 统计 Data/update 当前占用字节数。
qint64 bytes();

/// @brief 是否存在更新助手留下的 inprogress.txt（说明上次安装未收尾）。
/// @note 该标记存在时，回退备份和 job.txt 是恢复半安装状态的唯一依据，
///       所有清理入口都必须跳过，不能按普通缓存删除。
bool hasInterruptedUpdate();

/// @brief 清空更新缓存：删除所有版本包目录、全部回退备份、job.txt 和更新日志。
/// @return 实际释放的字节数；存在未完成更新标记时返回 0，不删除任何文件。
/// @note 保留更新助手副本、recover 副本和 inprogress.txt，避免影响正在进行/待恢复的更新。
qint64 clearAll();

/// @brief 启动兜底：删除比当前版本旧的下载包目录，保留当前/更新版本。
/// @param currentVersion 当前运行版本，如 "x.y.z"。
/// @return 删除的目录数。
int removeObsoleteVersions(const QString &currentVersion);

/// @brief 当前可用于回退的备份目录名（`版本-时间戳`）；没有返回空串。
/// @note 安装成功后上游只保留最新一份，这里按目录名倒序取第一个，与
///       pruneBackups 的排序口径一致；半安装状态下备份是恢复依据，不对外暴露。
QString latestBackupName();

/// @brief latestBackupName() 对应的版本号；没有备份返回空串。
QString latestBackupVersion();

/// @brief 只保留最近 keep 份回退备份，按目录名（版本-时间戳）倒序。
/// @return 删除的备份目录数。
int pruneBackups(int keep);

/// @brief 删除残留的 *.part、job.txt 和旧的 recover 助手副本。
/// @return 删除的文件数。
int removeStaleFiles();

} // namespace UpdateCache
