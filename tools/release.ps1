<#!
.SYNOPSIS
    构建 MusicVideoPlayer 便携发布包，并生成更新清单 latest.json 与 files.json。

.DESCRIPTION
    发布包平铺在 ZIP 根目录，包含主程序、source-probe-cli、原生更新助手、
    Qt 运行库/插件和 ffmpeg。Data/、log/、icons/ 属于用户数据，不进入发布包，
    更新助手也会拒绝覆盖这三个目录。

    默认产出：
      dist/latest.json
      dist/files.json
      dist/MusicVideoPlayer-<version>-win64.zip

.PARAMETER BuildDir
    Release 构建目录，默认 build-release。

.PARAMETER OutputDir
    发布产物目录，默认 dist。

.PARAMETER MirrorBaseUrl
    自有对象存储的安装包目录前缀。提供后会写入 latest.json 的 package.mirrors，
    例如 https://cdn.example.com/mvp/releases/1.0.0。
    只支持 HTTPS；留空则不写镜像。

.PARAMETER OfficialMirrorUrl
    固化到程序里的第二官方清单地址（对象存储上的 latest.json）。
    程序在 GitHub 不可达时会尝试它判断版本；留空则只使用 GitHub 官方清单。

.PARAMETER Notes
    更新说明，写入 latest.json 的 notes。

.PARAMETER SkipBuild
    跳过配置与编译，直接安装已有 BuildDir。

.PARAMETER KeepStaging
    保留 dist/staging 便于检查；默认成功后删除。
#>
[CmdletBinding()]
param(
    [string]$BuildDir = 'build-release',
    [string]$OutputDir = 'dist',
    [string]$MirrorBaseUrl = '',
    [string]$OfficialMirrorUrl = '',
    [string]$Notes = '',
    [switch]$SkipBuild,
    [switch]$KeepStaging
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$cmake = 'D:\Qt\Tools\CMake_64\bin\cmake.exe'
$qtRoot = 'D:\Qt\6.10.1\mingw_64'
$mingwBin = 'D:\Qt\Tools\mingw1310_64\bin'
$ninja = 'D:\Qt\Tools\Ninja\ninja.exe'
# CMake 在 enable_language(RC) 时按 PATH 解析 windres；把 MinGW 和 Qt 放到
# PATH 最前面，避免落到系统里不存在的 windres，或链接到错误的 Qt。
$env:PATH = "$mingwBin;$qtRoot\bin;$env:PATH"

function Invoke-Checked {
    param([string]$FilePath, [string[]]$Arguments)
    & $FilePath @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "命令失败（退出码 $LASTEXITCODE）：$FilePath $($Arguments -join ' ')"
    }
}

function Get-ProjectVersion {
    $text = Get-Content -LiteralPath (Join-Path $repo 'CMakeLists.txt') -Raw
    if ($text -notmatch 'project\s*\(\s*MusicVideoPlayer\s+VERSION\s+([0-9]+(?:\.[0-9]+){0,2})') {
        throw '无法从 CMakeLists.txt 读取项目版本'
    }
    return $Matches[1]
}

function ConvertTo-RelativeUnixPath {
    param([string]$Root, [string]$Path)
    $relative = [System.IO.Path]::GetRelativePath($Root, $Path).Replace('\', '/')
    return $relative
}

function Test-ProtectedPath {
    param([string]$Relative)
    $first = ($Relative -split '/')[0]
    return @('data', 'log', 'icons') -contains $first.ToLowerInvariant()
}

function Write-JsonFile {
    param([string]$Path, $Value)
    $json = $Value | ConvertTo-Json -Depth 8
    $utf8 = [System.Text.UTF8Encoding]::new($false)
    [System.IO.File]::WriteAllText($Path, $json, $utf8)
}

$version = Get-ProjectVersion
$buildPath = Join-Path $repo $BuildDir
$distPath = Join-Path $repo $OutputDir
$staging = Join-Path $distPath 'staging'
$packageName = "MusicVideoPlayer-$version-win64.zip"
$packagePath = Join-Path $distPath $packageName

Write-Host "版本：$version"
Write-Host "构建目录：$buildPath"

if (-not $SkipBuild) {
    if (-not (Test-Path -LiteralPath $cmake)) { throw "找不到 CMake：$cmake" }
    if (-not (Test-Path -LiteralPath $qtRoot)) { throw "找不到 Qt：$qtRoot" }

    $configureArgs = @(
        '-S', $repo,
        '-B', $buildPath,
        '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_PREFIX_PATH=$qtRoot",
        "-DCMAKE_C_COMPILER=$mingwBin\gcc.exe",
        "-DCMAKE_CXX_COMPILER=$mingwBin\g++.exe",
        "-DCMAKE_RC_COMPILER=$mingwBin\windres.exe",
        "-DCMAKE_MAKE_PROGRAM=$ninja",
        # 便携包要求 exe、DLL、插件都在同一个根目录；默认 bin/ 会让 exe
        # 与 Qt 插件分处两层，更新助手按程序目录替换时也会多一层。
        '-DCMAKE_INSTALL_BINDIR=.',
        '-DMVP_INSTALL_TESTS=OFF',
        '-DBUILD_TESTING=OFF'
    )
    if (-not [string]::IsNullOrWhiteSpace($OfficialMirrorUrl)) {
        if ($OfficialMirrorUrl -notmatch '^https://') {
            throw 'OfficialMirrorUrl 必须是 HTTPS 地址'
        }
        $configureArgs += "-DMVP_UPDATE_OFFICIAL_MIRROR_URL=$($OfficialMirrorUrl.Trim())"
    }
    Invoke-Checked $cmake ($configureArgs + '--fresh')
    Invoke-Checked $cmake @('--build', $buildPath, '--parallel', '8')
}

if (Test-Path -LiteralPath $staging) {
    Remove-Item -LiteralPath $staging -Recurse -Force
}
New-Item -ItemType Directory -Path $staging -Force | Out-Null
Invoke-Checked $cmake @('--install', $buildPath, '--prefix', $staging, '--config', 'Release')

# 某些 CMake/Qt 部署组合仍会把运行时放到 bin/；统一压平到发布包根目录。
$binDir = Join-Path $staging 'bin'
if ((Test-Path -LiteralPath $binDir) -and -not (Test-Path -LiteralPath (Join-Path $staging 'MusicVideoPlayer.exe'))) {
    Get-ChildItem -LiteralPath $binDir -Force | ForEach-Object {
        Move-Item -LiteralPath $_.FullName -Destination $staging -Force
    }
    Remove-Item -LiteralPath $binDir -Recurse -Force
}

$required = @('MusicVideoPlayer.exe', 'mvp_updater.exe', 'source-probe-cli.exe', 'Qt6Core.dll')
foreach ($name in $required) {
    if (-not (Test-Path -LiteralPath (Join-Path $staging $name))) {
        throw "发布目录缺少必要文件：$name"
    }
}

# 用户数据目录绝不进包；安装脚本即使意外写入也在这里清掉。
foreach ($name in @('Data', 'log', 'icons')) {
    $path = Join-Path $staging $name
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force
    }
}

Get-ChildItem -LiteralPath $staging -Recurse -File |
    Where-Object { $_.Extension -in @('.pdb', '.ilk') } |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }

$files = Get-ChildItem -LiteralPath $staging -Recurse -File | Sort-Object FullName
$relativeFiles = @()
$installSize = 0L
foreach ($file in $files) {
    $relative = ConvertTo-RelativeUnixPath $staging $file.FullName
    if ($relative -eq 'files.json' -or (Test-ProtectedPath $relative)) {
        continue
    }
    $relativeFiles += $relative
    $installSize += $file.Length
}
if ($relativeFiles.Count -eq 0) {
    throw '发布目录为空，无法生成 files.json'
}

$filesManifest = [ordered]@{
    schema = 'mvp-files-v1'
    generatedAt = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    files = $relativeFiles
}
$filesJsonPath = Join-Path $staging 'files.json'
Write-JsonFile $filesJsonPath $filesManifest
$installSize += (Get-Item -LiteralPath $filesJsonPath).Length

if (Test-Path -LiteralPath $packagePath) {
    Remove-Item -LiteralPath $packagePath -Force
}
[System.IO.Compression.ZipFile]::CreateFromDirectory(
    $staging,
    $packagePath,
    [System.IO.Compression.CompressionLevel]::Optimal,
    $false
)

$packageInfo = Get-Item -LiteralPath $packagePath
$sha256 = (Get-FileHash -LiteralPath $packagePath -Algorithm SHA256).Hash.ToLowerInvariant()

$tag = "v$version"
$packageUrl = "https://github.com/gong1-1989/MusicVideoPlayer/releases/download/$tag/$packageName"
$mirrors = @()
if (-not [string]::IsNullOrWhiteSpace($MirrorBaseUrl)) {
    $base = $MirrorBaseUrl.Trim().TrimEnd('/')
    if ($base -notmatch '^https://') {
        throw 'MirrorBaseUrl 必须是 HTTPS 地址'
    }
    $mirrors += "$base/$packageName"
}

$publishedAt = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
if ([string]::IsNullOrWhiteSpace($Notes)) {
    $Notes = "MusicVideoPlayer $version 完整便携更新包。"
}

$latest = [ordered]@{
    schema = 'mvp-update-v1'
    channel = 'stable'
    version = $version
    publishedAt = $publishedAt
    notes = $Notes
    package = [ordered]@{
        url = $packageUrl
        mirrors = $mirrors
        size = $packageInfo.Length
        installSize = $installSize
        sha256 = $sha256
        format = 'zip'
    }
}
$latestPath = Join-Path $distPath 'latest.json'
Write-JsonFile $latestPath $latest
Copy-Item -LiteralPath $filesJsonPath -Destination (Join-Path $distPath 'files.json') -Force

if (-not $KeepStaging) {
    Remove-Item -LiteralPath $staging -Recurse -Force
}

Write-Host ''
Write-Host '发布产物：'
Write-Host "  $packagePath"
Write-Host "  $latestPath"
Write-Host "  $(Join-Path $distPath 'files.json')"
Write-Host ("  ZIP 大小：{0:N1} MB" -f ($packageInfo.Length / 1MB))
Write-Host ("  SHA-256：{0}" -f $sha256)
Write-Host ("  更新包地址：{0}" -f $packageUrl)
if ($mirrors.Count -gt 0) {
    Write-Host ("  镜像地址：{0}" -f ($mirrors -join ', '))
} else {
    Write-Host '  未配置镜像；如需自有对象存储，请传 -MirrorBaseUrl https://...'
}
