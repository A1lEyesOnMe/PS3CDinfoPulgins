# Official SDK 4.75 build. src/ is the only maintained source tree.
# ASCII-only for Windows PowerShell 5.1.
param(
    [ValidateRange(0,5)][int]$ProbeLevel = 0,
    [ValidateRange(0,3)][int]$LookupMode = 0,
    [switch]$SafeMode,
    [switch]$EnableCover,
    [switch]$EnableExtraSlots,
    [switch]$CobraThread
)
$ErrorActionPreference = 'Continue'
. (Join-Path $PSScriptRoot 'portable_env.ps1')
$src = Join-Path $RepoRoot 'src'
$out = Join-Path $Ab 'plugin'
New-Item -ItemType Directory -Force -Path $out,$Build | Out-Null
$gcc = $Gcc
$lib = Join-Path $Ab 'polarssl/libpolarssl_official.a'
if (-not (Test-Path $gcc)) { throw "Official compiler missing: $gcc" }
if (-not (Test-Path $lib)) {
    & (Join-Path $PSScriptRoot 'build_polarssl_official.ps1')
    if (-not (Test-Path $lib)) { throw 'Official PolarSSL library was not built' }
}
$incs = @('-pipe','-O2','-nodefaultlibs',"-DPS3_PROBE_LEVEL=$ProbeLevel", "-DAMG_LOOKUP_MODE=$LookupMode",
    '-fno-builtin-printf','-fno-builtin-sprintf','-fno-builtin-snprintf','-fno-builtin-vsnprintf',
    '-include',"$RootFwd/include/no_libc.h",'-I',$Include,'-I',$src,'-I',$Pol,
    '-I',"$Sdk/target/ppu/include",'-I',"$Sdk/target/common/include")
if ($SafeMode -or $ProbeLevel -eq 4 -or $ProbeLevel -eq 5) { $incs += '-DPS3DK_SAFE_MODE' }
if ($EnableCover) { $incs += '-DAMG_ENABLE_COVER=1' }
if ($EnableExtraSlots) { $incs += '-DAMG_ENABLE_EXTRA_SLOTS=1' }
if ($CobraThread) { $incs += '-DPS3_USE_COBRA_THREAD=1' }
$units = @('main','amg_server','amg_patch','mem_write','toc_reader','musicbrainz','amg_response','debug','compat_impl')
Write-Host "CFG sdk=4.75 source=src probe=$ProbeLevel lookup=$LookupMode safe=$SafeMode cover=$EnableCover extra=$EnableExtraSlots cobra=$CobraThread"
$objs = @()
foreach ($u in $units) {
    $obj = Join-Path $out "$u.o"
    & $gcc @incs -c (Join-Path $src "$u.c") -o $obj 2> (Join-Path $out "$u.err")
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $u; see $out/$u.err" }
    $objs += $obj
}
Push-Location $Ab
try {
    & $gcc -mprx -mprx-with-runtime -save-temps $Spec -o 'plugin.prx' @objs `
        -L "$Sdk/target/ppu/lib" -L "$Ab/polarssl" -L $Libs `
        -lnet_stub -lfs_stub -lhttp_stub -lhttp_util_stub -lssl_stub -lpolarssl_official -lvshmain_export_stub -llv2_stub `
        2> (Join-Path $out 'link.err')
    if ($LASTEXITCODE -ne 0) { throw "Link failed; see $out/link.err" }
} finally { Pop-Location }
$prx = Join-Path $Build 'ps3_cd_info_plugin_official.prx'
$sprx = Join-Path $Build 'ps3_cd_info_plugin_official.sprx'
Copy-Item (Join-Path $Ab 'plugin.prx') $prx -Force
& $Strip --strip-debug --strip-section-header $prx
if ($LASTEXITCODE -ne 0) { throw 'PRX strip failed' }
& $Fself $prx $sprx
if ($LASTEXITCODE -ne 0) { throw 'SPRX packaging failed' }
$hash = (Get-FileHash $sprx -Algorithm SHA256).Hash
[ordered]@{sdk='4.75';source='src';probe=$ProbeLevel;lookup=$LookupMode;safe=[bool]($SafeMode -or $ProbeLevel -in 4,5);cover=[bool]$EnableCover;extra=[bool]$EnableExtraSlots;cobra=[bool]$CobraThread;sha256=$hash;bytes=(Get-Item $sprx).Length;builtAt=(Get-Date -Format o)} |
    ConvertTo-Json | Set-Content (Join-Path $Build 'build_config.json') -Encoding UTF8
Write-Host "SPRX: $((Get-Item $sprx).Length) bytes; SHA256=$hash"
