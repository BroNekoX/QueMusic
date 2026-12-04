# 维护脚本：重建 <repo>/ffmpeg/{include,lib}
#
# 正常构建**不需要**运行本脚本——这批文件随仓库提供、构建无需联网。
# 运行库 dll 不参与入库，构建时直接用 Qt 安装目录里的同名文件。
# 仅在更换 FFmpeg 版本或需重新生成导入库时使用。脚本本身全程不下载：
#   1) lib/      用 gendef + llvm-dlltool 从 Qt 自带 DLL 的导出表生成导入库
#   2) include/  仅换版本时指定 -SourceDir：复制本地源码头文件并补齐 configure 生成的两个头
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File cmake/fetch_ffmpeg.ps1
#   powershell -ExecutionPolicy Bypass -File cmake/fetch_ffmpeg.ps1 -SourceDir C:\ffmpeg-9.0.2
param(
    [string]$QtBin,       # Qt 的 bin 目录（含 avcodec-63.dll 等）
    [string]$Toolchain,   # llvm-mingw 的 bin（含 gendef.exe / llvm-dlltool.exe）
    [string]$SourceDir    # 可选的 FFmpeg 源码目录（已解压）
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$dest = Join-Path $root "ffmpeg"
$ffver = "9.0.2"
$modules = @{
    "avcodec-63"   = "libavcodec"
    "avformat-63"  = "libavformat"
    "avutil-61"    = "libavutil"
    "swresample-7" = "libswresample"
}

if (-not $QtBin) {
    $found = Get-ChildItem "C:\Qt" -Recurse -Depth 4 -Filter "avcodec-63.dll" -ErrorAction SilentlyContinue |
             Select-Object -First 1
    if ($found) { $QtBin = $found.DirectoryName }
}
if (-not $Toolchain) {
    $found = Get-ChildItem "C:\Qt\Tools" -Recurse -Depth 3 -Filter "llvm-dlltool.exe" -ErrorAction SilentlyContinue |
             Select-Object -First 1
    if (-not $found) {
        $found = Get-ChildItem "C:\Qt\Tools" -Recurse -Depth 3 -Filter "dlltool.exe" -ErrorAction SilentlyContinue |
                 Select-Object -First 1
    }
    if ($found) { $Toolchain = $found.DirectoryName }
}
if (-not $QtBin)     { throw "未找到 Qt 的 FFmpeg 共享库（avcodec-63.dll），请用 -QtBin 指定" }
if (-not $Toolchain) { throw "未找到 llvm-dlltool / dlltool，请用 -Toolchain 指定 MinGW 的 bin 目录" }

$dlltool = Join-Path $Toolchain "llvm-dlltool.exe"
if (-not (Test-Path $dlltool)) { $dlltool = Join-Path $Toolchain "dlltool.exe" }
if (-not (Test-Path $dlltool)) { throw "在 $Toolchain 下未找到 llvm-dlltool.exe 或 dlltool.exe" }

$gendef = Join-Path $Toolchain "gendef.exe"
$objdump = Join-Path $Toolchain "objdump.exe"
if (-not (Test-Path $gendef) -and -not (Test-Path $objdump)) {
    throw "在 $Toolchain 下既无 gendef.exe 也无 objdump.exe，无法提取 DLL 导出表"
}

New-Item -ItemType Directory -Force -Path (Join-Path $dest "lib") | Out-Null

$tmp = Join-Path $env:TEMP "quemusic-ffmpeg-def"
Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
Push-Location $tmp
foreach ($k in $modules.Keys) {
    $dllPath = Join-Path $QtBin "$k.dll"
    if (Test-Path $gendef) {
        & $gendef $dllPath | Out-Null
    } else {
        # 标准 MinGW 未自带 gendef 时，用 objdump -p 提取导出表生成 .def
        $inTable = $false
        $exports = New-Object System.Collections.Generic.List[string]
        $exports.Add("LIBRARY `"$k.dll`"")
        $exports.Add("EXPORTS")
        foreach ($line in (& $objdump -p $dllPath)) {
            if ($line -match '\[Ordinal/Name Pointer\] Table') { $inTable = $true; continue }
            if ($inTable) {
                if ([string]::IsNullOrWhiteSpace($line)) { break }
                if ($line -match '^\s*\[\s*\d+\]\s+(\S+)') { $exports.Add("  $($Matches[1])") }
            }
        }
        Set-Content -Path "$k.def" -Value $exports -Encoding ASCII
    }
    & $dlltool -d "$k.def" -D "$k.dll" `
        -l (Join-Path $dest "lib\$($modules[$k]).dll.a")
}
Pop-Location
Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue

if ($SourceDir) {
    foreach ($d in @("libavcodec", "libavformat", "libavutil", "libswresample")) {
        $target = Join-Path $dest "include\$d"
        New-Item -ItemType Directory -Force -Path $target | Out-Null
        Get-ChildItem (Join-Path $SourceDir "$d\*.h") | Copy-Item -Destination $target -Force
    }
    Copy-Item (Join-Path $SourceDir "COPYING.LGPLv2.1") (Join-Path $dest "LICENSE.txt") -Force
    # 这两个头由 configure 生成，源码包里没有
    Set-Content -Path (Join-Path $dest "include\libavutil\avconfig.h") -Encoding ASCII -Value @"
#ifndef AVUTIL_AVCONFIG_H
#define AVUTIL_AVCONFIG_H
#define AV_HAVE_BIGENDIAN 0
#define AV_HAVE_FAST_UNALIGNED 1
#endif
"@
    Set-Content -Path (Join-Path $dest "include\libavutil\ffversion.h") -Encoding ASCII `
        -Value "#define FFMPEG_VERSION `"$ffver`""
}

Write-Host "完成：$dest"
