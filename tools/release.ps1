<#!
.SYNOPSIS
    构建 MusicVideoPlayer 便携发布包，并生成更新清单 latest.json 与 files.json。

.DESCRIPTION
    发布包平铺在 ZIP 根目录，包含主程序、source-probe-cli、原生更新助手、
    Qt 运行库/插件和 ffmpeg。Data/、log/、icons/ 属于用户数据，不进入发布包，
    更新助手也会拒绝覆盖这三个目录。

    默认产出（每个版本一个独立目录，互不覆盖）：
      dist/<version>/latest.json
      dist/<version>/files.json
      dist/<version>/MusicVideoPlayer-<version>-win64.zip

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
    更新说明，写入 latest.json 的 notes。省略时自动读取 CHANGELOG.md
    当前版本小节的全部条目，避免设置页只显示一句摘要。

.PARAMETER SkipBuild
    跳过配置与编译，直接安装已有 BuildDir。

.PARAMETER KeepStaging
    保留 dist/<version>/staging 便于检查；默认成功后删除。

.PARAMETER QtRoot
    Qt 6 MinGW 64-bit 套件根目录，例如 C:\Qt\6.10.1\mingw_64。
    未传时读取环境变量 MVP_QT_ROOT；仍未设置则自动探测常见安装目录。

.PARAMETER CMakePath
    cmake.exe 的完整路径。未传时读取 MVP_CMAKE，再自动探测 Qt Tools 或 PATH。

.PARAMETER MinGwBin
    MinGW bin 目录，需包含 gcc.exe/g++.exe/windres.exe。
    未传时读取 MVP_MINGW_BIN，再自动探测 Qt Tools 或 PATH。

.PARAMETER NinjaPath
    ninja.exe 的完整路径。未传时读取 MVP_NINJA，再自动探测 Qt Tools 或 PATH。
#>
[CmdletBinding()]
param(
    [string]$BuildDir = 'build-release',
    [string]$OutputDir = 'dist',
    [string]$MirrorBaseUrl = '',
    [string]$OfficialMirrorUrl = '',
    [string]$Notes = '',
    [string]$QtRoot = '',
    [string]$CMakePath = '',
    [string]$MinGwBin = '',
    [string]$NinjaPath = '',
    [switch]$SkipBuild,
    [switch]$KeepStaging
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot

if ([System.Environment]::OSVersion.Platform -ne [System.PlatformID]::Win32NT) {
    throw 'release.ps1 只能构建 win64 发布包，请在 Windows x64 上运行。'
}

function Get-EnvironmentValue {
    param([string]$Name)
    if ([string]::IsNullOrWhiteSpace($Name)) { return '' }
    return [string]([System.Environment]::GetEnvironmentVariable($Name))
}

function Resolve-ExecutablePath {
    param(
        [string]$Explicit,
        [string]$EnvName,
        [string[]]$Fallbacks,
        [string]$Label,
        [string]$OptionName,
        [string]$LeafName
    )

    $candidates = @()
    $origin = '自动探测'
    $envValue = Get-EnvironmentValue $EnvName
    if (-not [string]::IsNullOrWhiteSpace($Explicit)) {
        $candidates = @($Explicit)
        $origin = "参数 -$OptionName"
    } elseif (-not [string]::IsNullOrWhiteSpace($envValue)) {
        $candidates = @($envValue)
        $origin = "环境变量 $EnvName"
    } else {
        $candidates = @($Fallbacks)
    }

    $checked = @()
    foreach ($candidate in $candidates) {
        if ([string]::IsNullOrWhiteSpace($candidate)) { continue }
        $raw = $candidate.Trim().Trim('"')
        if (Test-Path -LiteralPath $raw -PathType Container) {
            $raw = Join-Path $raw $LeafName
        }
        if (Test-Path -LiteralPath $raw -PathType Leaf) {
            return (Resolve-Path -LiteralPath $raw).Path
        }
        $checked += $raw
    }

    throw @"
$Label 未找到（来源：$origin）。
已检查：
$($checked -join "`n")
请改用 -$OptionName 参数或环境变量 $EnvName 指定。
"@
}

function Resolve-DirectoryPath {
    param(
        [string]$Explicit,
        [string]$EnvName,
        [string[]]$Fallbacks,
        [string]$Label,
        [string]$OptionName,
        [string[]]$Markers = @()
    )

    $candidates = @()
    $origin = '自动探测'
    $envValue = Get-EnvironmentValue $EnvName
    if (-not [string]::IsNullOrWhiteSpace($Explicit)) {
        $candidates = @($Explicit)
        $origin = "参数 -$OptionName"
    } elseif (-not [string]::IsNullOrWhiteSpace($envValue)) {
        $candidates = @($envValue)
        $origin = "环境变量 $EnvName"
    } else {
        $candidates = @($Fallbacks)
    }

    $checked = @()
    foreach ($candidate in $candidates) {
        if ([string]::IsNullOrWhiteSpace($candidate)) { continue }
        $raw = $candidate.Trim().Trim('"')
        if (-not (Test-Path -LiteralPath $raw -PathType Container)) {
            $checked += "$raw（目录不存在）"
            continue
        }
        $resolved = (Resolve-Path -LiteralPath $raw).Path
        $missing = @()
        foreach ($marker in $Markers) {
            if (-not (Test-Path -LiteralPath (Join-Path $resolved $marker))) {
                $missing += $marker
            }
        }
        if ($missing.Count -eq 0) {
            return $resolved
        }
        $checked += "$resolved（缺少 $($missing -join '、')）"
    }

    throw @"
$Label 未找到（来源：$origin）。
已检查：
$($checked -join "`n")
请改用 -$OptionName 参数或环境变量 $EnvName 指定。
"@
}

function Get-QtRootCandidates {
    $candidates = @(
        'D:\Qt\6.10.1\mingw_64',
        'C:\Qt\6.10.1\mingw_64'
    )
    $bases = @('D:\Qt', 'C:\Qt', (Join-Path $env:USERPROFILE 'Qt'))
    foreach ($base in $bases) {
        if (-not (Test-Path -LiteralPath $base -PathType Container)) { continue }
        $versions = Get-ChildItem -LiteralPath $base -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^6\.[0-9]+\.[0-9]+$' } |
            Sort-Object -Property { [version]$_.Name } -Descending
        foreach ($versionDir in $versions) {
            $candidates += Join-Path $versionDir.FullName 'mingw_64'
        }
    }
    return $candidates
}

function Get-MinGwCandidates {
    param([string]$QtRoot)

    $candidates = @()
    if (-not [string]::IsNullOrWhiteSpace($QtRoot)) {
        $versionRoot = Split-Path -Parent $QtRoot
        $qtBase = Split-Path -Parent $versionRoot
        if (-not [string]::IsNullOrWhiteSpace($qtBase)) {
            $qtTools = Join-Path $qtBase 'Tools'
            $exact = Join-Path $qtTools 'mingw1310_64\bin'
            if (Test-Path -LiteralPath $exact -PathType Container) {
                $candidates += $exact
            }
            if (Test-Path -LiteralPath $qtTools -PathType Container) {
                $dirs = Get-ChildItem -LiteralPath $qtTools -Directory -ErrorAction SilentlyContinue |
                    Where-Object { $_.Name -like 'mingw*' } |
                    Sort-Object -Property Name -Descending
                foreach ($dir in $dirs) {
                    $candidates += Join-Path $dir.FullName 'bin'
                }
            }
        }
    }
    $candidates += @(
        'D:\Qt\Tools\mingw1310_64\bin',
        'C:\Qt\Tools\mingw1310_64\bin'
    )
    foreach ($base in @('D:\Qt\Tools', 'C:\Qt\Tools')) {
        if (-not (Test-Path -LiteralPath $base -PathType Container)) { continue }
        $dirs = Get-ChildItem -LiteralPath $base -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -like 'mingw*' } |
            Sort-Object -Property Name -Descending
        foreach ($dir in $dirs) {
            $candidates += Join-Path $dir.FullName 'bin'
        }
    }
    $gpp = Get-Command g++.exe -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($null -ne $gpp) {
        $candidates += Split-Path -Parent $gpp.Source
    }
    return $candidates
}

function Test-CMakeVersion {
    param([string]$Path)
    $line = (& $Path --version 2>&1 | Select-Object -First 1)
    if ($line -notmatch 'cmake version ([0-9]+)\.([0-9]+)') {
        throw "无法识别 CMake 版本：$line"
    }
    $version = [version]('{0}.{1}' -f $Matches[1], $Matches[2])
    if ($version -lt [version]'3.24') {
        throw "release.ps1 需要 CMake 3.24+（--fresh 参数），当前为 $version。"
    }
}

$qtRoot = Resolve-DirectoryPath `
    -Explicit $QtRoot `
    -EnvName 'MVP_QT_ROOT' `
    -Fallbacks (Get-QtRootCandidates) `
    -Label 'Qt 6 MinGW 64-bit 套件' `
    -OptionName 'QtRoot' `
    -Markers @('bin\windeployqt.exe', 'bin\Qt6Core.dll', 'lib\cmake\Qt6\Qt6Config.cmake')

# 同一套 Qt 安装通常把 CMake、MinGW、Ninja 放在 <Qt 根>\Tools 下；
# 优先用与当前 QtRoot 配套的工具，避免另一台机器装了多套 Qt 时串用。
$qtTools = ''
$qtVersionRoot = Split-Path -Parent $qtRoot
if (-not [string]::IsNullOrWhiteSpace($qtVersionRoot)) {
    $qtBase = Split-Path -Parent $qtVersionRoot
    if (-not [string]::IsNullOrWhiteSpace($qtBase)) {
        $candidateTools = Join-Path $qtBase 'Tools'
        if (Test-Path -LiteralPath $candidateTools -PathType Container) {
            $qtTools = $candidateTools
        }
    }
}

$cmakeFallbacks = @()
if (-not [string]::IsNullOrWhiteSpace($qtTools)) {
    $cmakeFallbacks += Join-Path $qtTools 'CMake_64\bin\cmake.exe'
}
$cmakeFallbacks += @(
    'D:\Qt\Tools\CMake_64\bin\cmake.exe',
    'C:\Qt\Tools\CMake_64\bin\cmake.exe',
    'C:\Program Files\CMake\bin\cmake.exe'
)
$cmakeCommand = Get-Command cmake.exe -CommandType Application -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($null -ne $cmakeCommand) {
    $cmakeFallbacks += $cmakeCommand.Source
}
$cmake = Resolve-ExecutablePath `
    -Explicit $CMakePath `
    -EnvName 'MVP_CMAKE' `
    -Fallbacks $cmakeFallbacks `
    -Label 'CMake' `
    -OptionName 'CMakePath' `
    -LeafName 'cmake.exe'
Test-CMakeVersion $cmake

$mingwBin = Resolve-DirectoryPath `
    -Explicit $MinGwBin `
    -EnvName 'MVP_MINGW_BIN' `
    -Fallbacks (Get-MinGwCandidates -QtRoot $qtRoot) `
    -Label 'MinGW bin 目录' `
    -OptionName 'MinGwBin' `
    -Markers @('gcc.exe', 'g++.exe', 'windres.exe')

$ninjaFallbacks = @()
if (-not [string]::IsNullOrWhiteSpace($qtTools)) {
    $ninjaFallbacks += Join-Path $qtTools 'Ninja\ninja.exe'
}
$ninjaFallbacks += @(
    'D:\Qt\Tools\Ninja\ninja.exe',
    'C:\Qt\Tools\Ninja\ninja.exe'
)
$ninjaCommand = Get-Command ninja.exe -CommandType Application -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($null -ne $ninjaCommand) {
    $ninjaFallbacks += $ninjaCommand.Source
}
$ninja = Resolve-ExecutablePath `
    -Explicit $NinjaPath `
    -EnvName 'MVP_NINJA' `
    -Fallbacks $ninjaFallbacks `
    -Label 'Ninja' `
    -OptionName 'NinjaPath' `
    -LeafName 'ninja.exe'

# CMake 在 enable_language(RC) 时按 PATH 解析 windres；把 MinGW 和 Qt 放到
# PATH 最前面，避免落到系统里不存在的 windres，或链接到错误的 Qt。
$env:PATH = "$mingwBin;$qtRoot\bin;$env:PATH"

Write-Host '工具链：'
Write-Host "  Qt:    $qtRoot"
Write-Host "  CMake: $cmake"
Write-Host "  MinGW: $mingwBin"
Write-Host "  Ninja: $ninja"

# CMake 会把 RC 编译器路径原样写进 CMakeRCCompiler.cmake。传 Windows
# 反斜杠时，路径里的 \Q、\T 会被 CMake 当成非法转义符，配置直接失败。
# 统一转成正斜杠后再传给 -D，避免换机器/换 Qt 目录时踩到。
$cmakeQtRoot = $qtRoot.Replace('\', '/')
$cmakeMinGwBin = $mingwBin.Replace('\', '/')
$cmakeNinja = $ninja.Replace('\', '/')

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

    # 不用 [System.IO.Path]::GetRelativePath：它只存在于 .NET Core/.NET 5+，
    # 另一台机器若用 Windows PowerShell 5.1 会直接报方法不存在。
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd([char[]]@('\', '/'))
    $pathFull = [System.IO.Path]::GetFullPath($Path)
    $prefix = $rootFull + '\'
    if (-not $pathFull.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "文件不在发布目录内：$pathFull（根目录 $rootFull）"
    }
    $relative = $pathFull.Substring($prefix.Length)
    return $relative.Replace('\', '/')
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

# 从 CHANGELOG.md 读取指定版本的完整小节，转成适合 QLabel 纯文本显示的说明。
# 更新页直接展示 latest.json 的 notes；若发布时只传一句摘要，用户看到的
# “更新说明”就会缺少其余修复条目，因此默认以完整小节作为唯一数据源。
function Get-ChangelogNotes {
    param([string]$Version)
    $path = Join-Path $repo 'CHANGELOG.md'
    if (-not (Test-Path -LiteralPath $path)) { return '' }
    $utf8 = [System.Text.UTF8Encoding]::new($false)
    $text = [System.IO.File]::ReadAllText($path, $utf8)
    $pattern = "(?ms)^## v" + [regex]::Escape($Version) +
        "\s*-[^\r\n]*\r?\n(.*?)(?=^## v|\z)"
    $match = [regex]::Match($text, $pattern)
    if (-not $match.Success) { return '' }

    $result = New-Object System.Collections.Generic.List[string]
    foreach ($line in ($match.Groups[1].Value -split '\r?\n')) {
        $value = $line.Trim()
        if ([string]::IsNullOrWhiteSpace($value)) { continue }
        if ($value -match '^###\s+(.+)$') {
            if ($result.Count -gt 0) { $result.Add('') }
            $result.Add('【' + $Matches[1].Trim() + '】')
            continue
        }
        $value = $value.Replace('`', '')
        if ($value -match '^-\s+(.+)$') {
            $result.Add('• ' + $Matches[1].Trim())
        } else {
            $result.Add($value)
        }
    }
    if ($result.Count -eq 0) { return '' }
    return ($result -join "`n")
}

$version = Get-ProjectVersion
$buildPath = Join-Path $repo $BuildDir
$distPath = Join-Path $repo $OutputDir
# 每个版本单独一个目录：latest.json/files.json 与 ZIP 一起归档，
# 下次构建新版本不会再覆盖上一版的清单。
$versionPath = Join-Path $distPath $version
$staging = Join-Path $versionPath 'staging'
$packageName = "MusicVideoPlayer-$version-win64.zip"
$packagePath = Join-Path $versionPath $packageName

New-Item -ItemType Directory -Path $versionPath -Force | Out-Null

Write-Host "版本：$version"
Write-Host "构建目录：$buildPath"
Write-Host "发布目录：$versionPath"

if (-not $SkipBuild) {
    if (-not (Test-Path -LiteralPath $cmake)) { throw "找不到 CMake：$cmake" }
    if (-not (Test-Path -LiteralPath $qtRoot)) { throw "找不到 Qt：$qtRoot" }

    $configureArgs = @(
        '-S', $repo,
        '-B', $buildPath,
        '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_PREFIX_PATH=$cmakeQtRoot",
        "-DCMAKE_C_COMPILER=$cmakeMinGwBin/gcc.exe",
        "-DCMAKE_CXX_COMPILER=$cmakeMinGwBin/g++.exe",
        "-DCMAKE_RC_COMPILER=$cmakeMinGwBin/windres.exe",
        "-DCMAKE_MAKE_PROGRAM=$cmakeNinja",
        # 便携包要求 exe、DLL、插件都在同一个根目录。Qt 部署脚本在 bin 安装时
        # 会写出 Prefix=..，压平后必须改回根目录，否则运行时会到发布目录之外找插件。
        '-DCMAKE_INSTALL_BINDIR=bin',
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

# windeployqt 在 exe 位于 bin/ 时会生成 Prefix=..。压平后 exe、plugins、
# translations 都在包根目录，仍用上一级前缀会让 Qt 找不到 qwindows.dll。
# 这里统一改成以 exe 所在目录为根，兼容两种安装布局。
$qtConfPath = Join-Path $staging 'qt.conf'
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText(
    $qtConfPath,
    "[Paths]`r`nPrefix = .`r`nBinaries = .`r`n",
    $utf8NoBom
)

# 发布包布局规则（下一版口径，改动前先读这段）：
# 1) 根目录只放入口程序和必需运行库：MusicVideoPlayer.exe、mvp_updater.exe、
#    source-probe-cli.exe、Qt6*.dll、libstdc++/libgcc_s_seh/libwinpthread、
#    opengl32sw.dll、D3Dcompiler_47.dll。DLL 不单独收进 dll\ 子目录：Windows
#    只从 exe 同目录或 PATH 解析隐式依赖，收进子目录就得另做无 Qt 的启动器并
#    改写更新器的重启目标，代价大于收益，本轮明确不做。
# 2) 已经在子目录的不再回流根目录：ffmpeg\、plugins\、translations\、
#    resources\、licenses\。
# 3) 文档随包：外部解析器使用说明放在 resources\SPLRead.md，缺失即判定打包失败。
$required = @('MusicVideoPlayer.exe', 'mvp_updater.exe', 'source-probe-cli.exe', 'Qt6Core.dll',
              'resources/ui-icons.json', 'resources/README.md', 'resources/SPLRead.md')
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
    $Notes = Get-ChangelogNotes -Version $version
}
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
$latestPath = Join-Path $versionPath 'latest.json'
Write-JsonFile $latestPath $latest
Copy-Item -LiteralPath $filesJsonPath -Destination (Join-Path $versionPath 'files.json') -Force

if (-not $KeepStaging) {
    Remove-Item -LiteralPath $staging -Recurse -Force
}

Write-Host ''
Write-Host '发布产物：'
Write-Host "  $packagePath"
Write-Host "  $latestPath"
Write-Host "  $(Join-Path $versionPath 'files.json')"
Write-Host ("  ZIP 大小：{0:N1} MB" -f ($packageInfo.Length / 1MB))
Write-Host ("  SHA-256：{0}" -f $sha256)
Write-Host ("  更新包地址：{0}" -f $packageUrl)
if ($mirrors.Count -gt 0) {
    Write-Host ("  镜像地址：{0}" -f ($mirrors -join ', '))
} else {
    Write-Host '  未配置镜像；如需自有对象存储，请传 -MirrorBaseUrl https://...'
}
Write-Host ''
Write-Host ("上传三个资产到 GitHub Release 后，务必运行一次自检：pwsh -File tools\verify_release.ps1 -Version {0}" -f $Version)
Write-Host '（v1.1.15 曾漏传 latest.json，导致最低版本检查更新直接 404，这条自检就是为此加的。）'
