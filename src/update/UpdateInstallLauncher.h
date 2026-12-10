#ifndef UPDATE_INSTALL_LAUNCHER_H
#define UPDATE_INSTALL_LAUNCHER_H

#include "update/UpdateManifest.h"

#include <QString>

/// 把下载完成的安装包交给独立更新助手。
/// 这里只负责准备 job 文件和启动进程；替换文件、备份、回滚全部在
/// mvp_updater.exe 内完成，主程序退出后不再持有任何文件锁。
namespace UpdateInstallLauncher {

/// 检查程序目录下是否存在 mvp_updater.exe。
bool updaterAvailable();

/// 启动更新助手。成功后调用方应立即退出主程序；失败时 error 给出原因。
bool launch(const UpdateManifest &manifest, const QString &packagePath,
            QString *error = nullptr);

/// @brief 启动更新助手，把程序目录回退到安装时保留的上一版本备份。
/// @note 与安装同样要先把助手复制到 Data/update，等主程序退出后才替换文件。
bool launchRollback(QString *error = nullptr);

} // namespace UpdateInstallLauncher

#endif // UPDATE_INSTALL_LAUNCHER_H
