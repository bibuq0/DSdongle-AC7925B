# DS5 Dongle 构建脚本（区分 debug / release）
#
# 用法：
#   .\tools\build.ps1              # debug：保留串口日志
#   .\tools\build.ps1 -Release     # release：关闭全部调试日志
#   .\tools\build.ps1 -Release -Keep   # 构建后不还原 app_config.h（默认会还原）
#
# 产物：
#   dist\debug\jl_isd.ufw / dist\release\jl_isd.ufw
#
# 说明：脚本通过临时修改 include/app_config.h 里的 DS5_RELEASE_BUILD 来切换，
#       构建结束后自动还原（-Keep 时保留），避免误提交。

param(
    [switch]$Release,
    [switch]$Keep,
    [string]$Target = "ac792n_ds5dongle",
    [int]$Jobs = 8
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$root      = Split-Path -Parent $scriptDir
$sdkDir    = Join-Path $root "sdk"
$cfgFile   = Join-Path $root "sdk\apps\ds5dongle\include\app_config.h"
$makeExe   = Join-Path $sdkDir "tools\utils\make.exe"
$ufwSrc    = Join-Path $root "sdk\cpu\wl83\tools\jl_isd.ufw"
$mode      = if ($Release) { "release" } else { "debug" }
$distDir   = Join-Path $root "dist\$mode"

foreach ($p in @($cfgFile, $makeExe)) {
    if (-not (Test-Path $p)) { throw "找不到必要文件：$p" }
}

# ---- 1. 备份并设置 DS5_RELEASE_BUILD ----
$original = Get-Content $cfgFile -Raw
$value    = if ($Release) { "1" } else { "0" }
$patched  = [regex]::Replace($original,
    '(#define\s+DS5_RELEASE_BUILD\s+)\d+',
    "`${1}$value", 1)

Write-Host "[build] 模式：$mode（DS5_RELEASE_BUILD=$value）" -ForegroundColor Cyan
[System.IO.File]::WriteAllText($cfgFile, $patched)

try {
    # ---- 2. 编译 ----
    $env:PATH = (Join-Path $sdkDir "tools\utils") + ";" + $env:PATH
    Push-Location $sdkDir
    try {
        & $makeExe $Target "-j$Jobs"
        if ($LASTEXITCODE -ne 0) { throw "编译失败（exit $LASTEXITCODE）" }
    } finally {
        Pop-Location
    }

    # ---- 3. 收集产物 ----
    if (-not (Test-Path $ufwSrc)) { throw "未找到固件：$ufwSrc" }
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null
    Copy-Item $ufwSrc (Join-Path $distDir "jl_isd.ufw") -Force
    $size = [math]::Round((Get-Item (Join-Path $distDir "jl_isd.ufw")).Length / 1024, 1)
    Write-Host "[build] 完成：dist\$mode\jl_isd.ufw（$size KB）" -ForegroundColor Green
} finally {
    # ---- 4. 还原 app_config.h ----
    if ($Keep) {
        Write-Host "[build] -Keep：保留 DS5_RELEASE_BUILD=$value" -ForegroundColor Yellow
    } else {
        [System.IO.File]::WriteAllText($cfgFile, $original)
        Write-Host "[build] app_config.h 已还原"
    }
}
