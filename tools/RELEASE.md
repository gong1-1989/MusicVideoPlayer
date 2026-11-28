# MusicVideoPlayer 发布与更新

版本号只在 `CMakeLists.txt` 的 `project(... VERSION ...)` 维护。构建、RC 资源、
程序内版本和更新包文件名都从这里取值。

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
SHA-256 必须与 GitHub 清单完全一致，否则程序只把它当下载镜像，不会采信它的版本判断。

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
