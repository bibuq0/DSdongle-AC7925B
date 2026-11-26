# 构建非 LTO 版 libopus.a（用于把 Opus 编码侧搬进片内 SRAM）
#
# 背景：
#   - SDK 自带的是 LTO bitcode 库，链接后只有一个 .text 段，
#     sdk_ld_sdram.c 里的函数级放置规则无法匹配；
#   - 改成非 LTO 后，目标文件带 .text.<函数名>，即可按函数搬进 ram0。
#
# 用法（在仓库根目录执行）：
#   pwsh -File tools/build_opus_nolto.ps1
#
# 产物：sdk/lib/opus_jieli/build/lib/libopus.a （原 LTO 版备份为 libopus_lto_backup.a）

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$libDir = Join-Path $root 'sdk\lib\opus_jieli'
$buildDir = Join-Path $libDir 'build_nolto'
$ltoBuild = Join-Path $libDir 'build'

# 1. 取出原 LTO 构建的编译参数，去掉 -flto
$cache = Join-Path $ltoBuild 'CMakeCache.txt'
if (-not (Test-Path $cache)) { throw "找不到 $cache，请先用 SDK 正常编译一次生成该目录" }
$line = Get-Content $cache | Where-Object { $_ -like 'CMAKE_C_FLAGS:STRING=*' } | Select-Object -First 1
$flags = $line.Substring('CMAKE_C_FLAGS:STRING='.Length)
$flagsNoLto = (($flags -split ' ' | Where-Object { $_ -ne '-flto' }) -join ' ')

# 2. 配置（Ninja）
$cmake = 'cmake'
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (-not $ninja) { throw '需要 ninja（pip install ninja）' }
$env:PATH = "C:\JL\pi32\bin;" + (Split-Path $ninja) + ";" + $env:PATH

& $cmake -S $libDir -B $buildDir -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_MAKE_PROGRAM="$ninja" "-DCMAKE_C_FLAGS=$flagsNoLto" -DOPUS_NOLTO_SAFE_CODEC=ON
if ($LASTEXITCODE -ne 0) { throw 'cmake 配置失败' }

# 3. 清空本工程用不到、且会触发 pi32v2 后端 bug(code=70) 的源码
$src = Join-Path $buildDir '_deps\opus_upstream-src\src'
foreach ($f in @('opus_multistream_encoder.c', 'opus_projection_encoder.c')) {
    $p = Join-Path $src $f
    if (Test-Path $p) {
        if (-not (Test-Path "$p.bak")) { Copy-Item $p "$p.bak" }
        Set-Content $p '/* unused in ds5dongle; pi32v2 backend ICEs on this file (code=70) */' -NoNewline
    }
}

# 4. 编译
& $ninja -C $buildDir
if ($LASTEXITCODE -ne 0) { throw 'ninja 构建失败' }

# 5. 替换 SDK 使用的库（保留 LTO 版备份）
$newLib = Join-Path $buildDir 'lib\libopus.a'
$dstLib = Join-Path $ltoBuild 'lib\libopus.a'
if (Test-Path $dstLib) { Copy-Item $dstLib (Join-Path $ltoBuild 'lib\libopus_lto_backup.a') -Force }
Copy-Item $newLib $dstLib -Force
Write-Host "已替换: $dstLib" -ForegroundColor Green
Write-Host '现在重新编译应用即可：make ac792n_ds5dongle' -ForegroundColor Green
