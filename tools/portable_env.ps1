# portable_env.ps1 -- 所有路径都相对于仓库根，换机器不用改代码。
#
# 用法（在别的脚本里）：
#     . "$PSScriptRoot\portable_env.ps1"
#     ... 然后直接用 $Sdk $Tc $RootFwd $Ab $Libs $Scetool $Pol
#
# 目录约定（可被环境变量覆盖）：
#     $env:CDINFO_SDK_ROOT   -> 默认 D:\PS3officialSDK\sdk475\cell
#     $env:CDINFO_TC_ROOT    -> 默认 D:\PS3officialSDK\toolchain\cell
#     $env:CDINFO_LIBS       -> 默认 <repo>\third_party\libs
#     $Ab/$Build             -> <repo>\build\_tmp、<repo>\build（且只有这一个构建目录）
#
# NOTE: keep this file ASCII-only; Windows PowerShell 5.1 misreads UTF-8 w/o BOM.

$RepoRoot = Split-Path $PSScriptRoot -Parent
if (-not $RepoRoot) { throw 'portable_env: cannot resolve repo root' }

# gcc/scetool 都吃正斜杠，统一给一份
$RootFwd = $RepoRoot -replace '\\', '/'

$Sdk = $env:CDINFO_SDK_ROOT
if (-not $Sdk) { $Sdk = 'D:\PS3officialSDK\sdk475\cell' }

$Tc = $env:CDINFO_TC_ROOT
if (-not $Tc) { $Tc = 'D:\PS3officialSDK\toolchain\cell' }

$Libs = $env:CDINFO_LIBS
if (-not $Libs) { $Libs = Join-Path $RepoRoot 'third_party\libs' }

$Ab      = Join-Path $RepoRoot 'build\_tmp'
$Build   = Join-Path $RepoRoot 'build'
$Tests   = Join-Path $RepoRoot 'tests'
$Include = Join-Path $RepoRoot 'include'
$Src     = Join-Path $RepoRoot 'src'
$Pol     = Join-Path $RepoRoot 'portlibs\scripts\polarssl-1.3.9\include'
$Scetool = Join-Path $RepoRoot 'third_party\scetool'
$TmpDir  = Join-Path $Ab 'tmp'

$Gcc     = Join-Path $Tc  'host-win32\ppu\bin\ppu-lv2-gcc.exe'
$Strip   = Join-Path $Sdk 'host-win32\bin\ppu-lv2-prx-strip.exe'
$Fself   = Join-Path $Sdk 'host-win32\bin\make_fself.exe'
$SnBin   = Join-Path $Sdk 'host-win32\sn\bin'
$HostBin = Join-Path $Sdk 'host-win32\bin'
$PpuBin  = Join-Path $Tc  'host-win32\ppu\bin'

# specs 走正斜杠，避免老 gcc 把反斜杠当转义
$Spec = '-specs=' + ((Join-Path $Sdk 'target/ppu/lib/prxspec.4.1.1') -replace '\\', '/')

# 工具链老 gcc 在无 TMPDIR 时会静默 exit 3，统一把临时目录指到仓库里
$env:TMPDIR = $TmpDir
$env:TMP    = $TmpDir
$env:TEMP   = $TmpDir
if (-not (Test-Path $TmpDir)) { New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null }

# PATH 顺序有讲究：ppu 工具链在前，ps3ppuld 在 sn\bin
$env:PATH = (@($PpuBin, $SnBin, $HostBin) + ($env:PATH -split ';')) -join ';'
