# MusicVideoPlayer 发布与更新

版本号只在 `CMakeLists.txt` 的 `project(... VERSION ...)` 维护。构建、RC 资源、
程序内版本和更新包文件名都从这里取值。

## 工具链配置

`release.ps1` 不再要求 Qt 一定装在 `D:\Qt`。它按以下顺序解析四个工具路径：

1. 命令行参数；
2. 环境变量；
3. 自动探测：优先使用与已解析 Qt 套件同一安装目录下的 `Tools`，再查
   `D:\Qt`、`C:\Qt`、`%USERPROFILE%\Qt` 和 PATH。

| 用途 | 命令行参数 | 环境变量 |
| --- | --- | --- |
| Qt 6 MinGW 64-bit 套件根目录 | `-QtRoot` | `MVP_QT_ROOT` |
| `cmake.exe` | `-CMakePath` | `MVP_CMAKE` |
| MinGW 的 `bin` 目录 | `-MinGwBin` | `MVP_MINGW_BIN` |
| `ninja.exe` | `-NinjaPath` | `MVP_NINJA` |

要求：Windows x64、Qt 6.8+ 的 MinGW 64-bit 套件、CMake 3.24+。
Qt 目录必须包含 `bin\windeployqt.exe`、`bin\Qt6Core.dll` 和
`lib\cmake\Qt6\Qt6Config.cmake`；MinGW 目录必须包含 `gcc.exe`、`g++.exe`
和 `windres.exe`。脚本兼容 Windows PowerShell 5.1 和 PowerShell 7。

换机器时可以直接传参数：

```powershell
.\tools\release.ps1 `
  -QtRoot C:\Qt\6.10.1\mingw_64 `
  -CMakePath C:\Qt\Tools\CMake_64\bin\cmake.exe `
  -MinGwBin C:\Qt\Tools\mingw1310_64\bin `
  -NinjaPath C:\Qt\Tools\Ninja\ninja.exe
```

也可以只在当前 PowerShell 会话里设置环境变量：

```powershell
$env:MVP_QT_ROOT = 'C:\Qt\6.10.1\mingw_64'
$env:MVP_CMAKE = 'C:\Qt\Tools\CMake_64\bin\cmake.exe'
$env:MVP_MINGW_BIN = 'C:\Qt\Tools\mingw1310_64\bin'
$env:MVP_NINJA = 'C:\Qt\Tools\Ninja\ninja.exe'
.\tools\release.ps1
```

显式参数优先于环境变量，环境变量优先于自动探测。路径不存在或缺少必要文件时，
脚本会在构建前列出已检查的候选路径并中止，不会生成半成品包。

## 生成发布包

```powershell
.\tools\release.ps1
```

默认使用 `build-release`（Release + Ninja + MinGW）安装到 `dist/staging`，然后
生成：

- `dist/MusicVideoPlayer-<version>-win64.zip`：完整便携包，平铺在 ZIP 根目录。
- `dist/files.json`：ZIP 内安装文件清单，更新助手按它替换和删除旧文件。
- `dist/latest.json`：更新清单，包含版本、包地址、大小、SHA-256。

`Data/`、`log/`、`icons/` 不会进入发布包；更新助手也会拒绝写入或删除这三个目录。

如果对象存储已经可用：

```powershell
.\tools\release.ps1 `
  -MirrorBaseUrl https://cdn.example.com/mvp/releases/1.0.0 `
  -OfficialMirrorUrl https://cdn.example.com/mvp/releases/latest.json
```

`MirrorBaseUrl` 只写入 `package.mirrors`，作为安装包下载镜像；`OfficialMirrorUrl`
会编译进程序，GitHub 清单不可达时用它判断版本。两者都必须是 HTTPS。
程序运行期不再提供界面输入自定义镜像，发布时固定下来的地址就是唯一入口。

## 上传 GitHub Release

1. 版本号改好后构建，确认 `dist/latest.json` 的版本和 ZIP 一致。
2. 创建 tag `v<version>`，例如 `v1.0.0`。
3. 上传以下文件到该 Release：
   - `MusicVideoPlayer-<version>-win64.zip`
   - `latest.json`
   - `files.json`（便于人工核对，程序不直接下载它）
4. 确认 `https://github.com/gong1-1989/MusicVideoPlayer/releases/latest/download/latest.json`
   可访问，且 `package.url` 指向本次 ZIP。

对象存储镜像需要同样上传 ZIP 和 `latest.json`；`latest.json` 的版本、包大小和
SHA-256 必须与 GitHub 清单完全一致，否则程序不会采信它的版本判断。镜像地址只
在构建或发布清单中固定，不通过程序界面添加。

## 本地验证

```powershell
# 全量回归
D:\Qt\Tools\CMake_64\bin\ctest.exe --test-dir build\Desktop_Qt_6_10_1_MinGW_64_bit_Debug --output-on-failure

# 从发布 ZIP 解压后离屏启动
$env:MVP_DATA_DIR = "$env:TEMP\mvp-release-test"
$env:QT_QPA_PLATFORM = 'offscreen'
& .\dist\staging\MusicVideoPlayer.exe
```

更新助手可以单独验证：用 `restart=0` 的 `job.txt` 指向临时 target，确认
`files.json` 校验、备份、替换、旧文件删除和 `--recover` 回滚。
