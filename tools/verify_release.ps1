<#
.SYNOPSIS
    发布后自检：确认 GitHub Release 上的三个资产都已上传且可访问。

.DESCRIPTION
    只读校验，不需要 token：对 releases/download/<version>/ 下的三个资产逐个发
    HEAD 请求，并比对 latest.json 里的版本号、清单哈希与本地 dist 产物。
    背景：v1.1.15 手工上传时漏传 latest.json，导致
    releases/latest/download/latest.json 变成 404，所有版本“检查更新”直接报错。
    发布脚本只负责产出本地文件，这一步必须在上传完成后手工跑一次。

.PARAMETER Version
    要校验的版本号，例如 1.1.16；省略时取 CMakeLists.txt 里的 project VERSION。

.PARAMETER Repo
    GitHub 仓库，默认 gong1-1989/MusicVideoPlayer。

.PARAMETER DistDir
    本地产物目录，默认仓库下的 dist；存在 $DistDir/<version> 时用于比对哈希与大小。

.EXAMPLE
    pwsh -File tools\verify_release.ps1 -Version 1.1.16
#>
param(
    [string]$Version = '',
    [string]$Repo = 'gong1-1989/MusicVideoPlayer',
    [string]$DistDir = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($DistDir)) {
    $DistDir = Join-Path $root 'dist'
}

if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmake = Get-Content -LiteralPath (Join-Path $root 'CMakeLists.txt')
    $line = $cmake | Select-String -Pattern 'project\(MusicVideoPlayer VERSION ([0-9.]+)' |
        Select-Object -First 1
    if ($null -eq $line) {
        throw '无法从 CMakeLists.txt 读出 project VERSION，请显式传 -Version'
    }
    $Version = $line.Matches[0].Groups[1].Value
}

$base = "https://github.com/$Repo/releases/download/v$Version"
$assets = @(
    "MusicVideoPlayer-$Version-win64.zip",
    'latest.json',
    'files.json'
)

function Get-RemoteHead([string]$url) {
    # GitHub 在本机时通时不通（TLS 握手会偶发失败），单次失败不代表资产缺失；
    # 三次重试后仍 0 才算网络问题，404 才说明真没传上去。
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            $response = Invoke-WebRequest -Uri $url -Method Head -MaximumRedirection 10 `
                -TimeoutSec 60 -UseBasicParsing
            return [pscustomobject]@{
                Ok = $true
                Status = [int]$response.StatusCode
                Length = $response.Headers['Content-Length']
                Message = ''
            }
        } catch {
            $status = 0
            if ($null -ne $_.Exception.Response) {
                $status = [int]$_.Exception.Response.StatusCode
            }
            if ($status -ne 0) {
                return [pscustomobject]@{ Ok = $false; Status = $status; Length = $null
                                          Message = $_.Exception.Message }
            }
            if ($attempt -lt 3) {
                Start-Sleep -Seconds 2
                continue
            }
            return [pscustomobject]@{ Ok = $false; Status = 0; Length = $null
                                      Message = $_.Exception.Message }
        }
    }
}

function Read-JsonText([string]$url) {
    $response = Invoke-WebRequest -Uri $url -TimeoutSec 60 -UseBasicParsing
    if ($response.Content -is [byte[]]) {
        return [System.Text.Encoding]::UTF8.GetString($response.Content)
    }
    return [string]$response.Content
}

$failures = @()
Write-Host "校验 v$Version（$Repo）"
foreach ($name in $assets) {
    $url = "$base/$name"
    $head = Get-RemoteHead $url
    if ($head.Ok -and $head.Status -ge 200 -and $head.Status -lt 400) {
        Write-Host ("  [OK]   {0}  HTTP {1}" -f $name, $head.Status)
    } elseif ($head.Status -eq 0) {
        Write-Host ("  [网络] {0}  TLS/连接失败：{1}" -f $name, $head.Message)
        $failures += "$name (网络不可达，未能确认)"
    } else {
        Write-Host ("  [FAIL] {0}  HTTP {1}" -f $name, $head.Status)
        $failures += $name
    }
}

$localDir = Join-Path $DistDir $Version
if (Test-Path -LiteralPath $localDir) {
    $localZip = Join-Path $localDir "MusicVideoPlayer-$Version-win64.zip"
    $localLatest = Join-Path $localDir 'latest.json'
    if (Test-Path -LiteralPath $localLatest) {
        try {
            $latest = Get-Content -LiteralPath $localLatest -Raw | ConvertFrom-Json
            if ($latest.version -ne $Version) {
                Write-Host ("  [FAIL] latest.json 版本号是 {0}，不是 {1}" -f $latest.version, $Version)
                $failures += 'latest.json version'
            } else {
                Write-Host ("  [OK]   latest.json version={0}" -f $latest.version)
            }
            $remoteLatest = Read-JsonText "$base/latest.json"
            $remote = $remoteLatest | ConvertFrom-Json
            if ($remote.version -ne $latest.version) {
                Write-Host ("  [FAIL] 线上 latest.json 版本 {0} 与本地 {1} 不一致" -f `
                        $remote.version, $latest.version)
                $failures += 'remote latest version'
            } elseif ($remote.package.sha256 -ne $latest.package.sha256) {
                Write-Host '  [FAIL] 线上 latest.json 的 package.sha256 与本地不一致'
                $failures += 'remote latest sha'
            } else {
                Write-Host ("  [OK]   线上 latest.json 与本地一致（sha {0}）" -f `
                        $latest.package.sha256.Substring(0, 12))
            }
        } catch {
            Write-Host ("  [FAIL] 读取 latest.json 失败：{0}" -f $_.Exception.Message)
            $failures += 'latest.json read'
        }
    }
    if ((Test-Path -LiteralPath $localZip) -and (Test-Path -LiteralPath $localLatest)) {
        $localSha = (Get-FileHash -LiteralPath $localZip -Algorithm SHA256).Hash
        $declared = (Get-Content -LiteralPath $localLatest -Raw | ConvertFrom-Json).package.sha256
        if ($localSha -ne $declared) {
            Write-Host '  [FAIL] 本地 latest.json 的 sha256 与本地 ZIP 不一致'
            $failures += 'local zip sha'
        } else {
            Write-Host '  [OK]   本地 latest.json 哈希与本地 ZIP 一致'
        }
    }
} else {
    Write-Host ("  [SKIP] 本地没有 {0}，跳过哈希比对" -f $localDir)
}

if ($failures.Count -gt 0) {
    Write-Host ''
    Write-Host ("校验失败 {0} 项：" -f $failures.Count)
    foreach ($item in $failures) {
        Write-Host "  - $item"
    }
    exit 1
}

Write-Host ''
Write-Host '三个资产齐全且可访问。'
exit 0
