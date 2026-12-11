# Build netprobe_v2 L0..L6 with ZERO libc imports (no sys_libc in .lib.stub),
# link with the upstream vcxproj flags, sign with the upstream scetool recipe.
#
# Why: a PRX that imports sys_libc cannot be started inside VSH - import
# resolution fails at sys_prx_start_module and module_start never runs.
# Verified: resulting .lib.stub lists only sysPrxForUser / sys_fs / sys_net.
$ErrorActionPreference = 'Continue'

. (Join-Path $PSScriptRoot 'portable_env.ps1')

$sdk  = $Sdk
$tc   = $Tc
$root = 'D:/PS3officialSDK/sdk475/cell'
$ab   = $Ab
$src  = (Join-Path $Tests 'netprobe/netprobe_v2.c')
$out  = (Join-Path $Tests 'netprobe/v2_nolibc')
$tmp  = $TmpDir
New-Item -ItemType Directory -Force -Path $out, $tmp | Out-Null

$env:TMPDIR = $tmp; $env:TMP = $tmp; $env:TEMP = $tmp
$env:PATH = "$tc\host-win32\ppu\bin;$sdk\host-win32\sn\bin;$sdk\host-win32\bin;$env:PATH"

$gcc   = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$spec  = "-specs=$root/target/ppu/lib/prxspec.4.1.1"
$nolib = "$RootFwd/include/no_libc.h"
$scetool = $Scetool

$cfiles = @('-pipe','-O2','-nodefaultlibs',
            '-fno-builtin-printf','-fno-builtin-sprintf',
            '-fno-builtin-snprintf','-fno-builtin-vsnprintf',
            '-include', $nolib,
            '-I', "$sdk\target\ppu\include", '-I', "$sdk\target\common\include")

$ldflags = @('-mprx','-save-temps',$spec,
             '-Wl,-zgenprx','-Wl,-zgenstub','-Wl,--strip-unused-data',
             '-L', "$root/target/ppu/lib")

Push-Location $ab
$rows = @()
foreach ($L in 0..6) {
    $obj = "$out\np_L$L.o"
    $prx = "$out\netprobe_v2_L$L.prx"
    $sprx = "$out\netprobe_v2_L${L}_nolibc.sprx"
    Remove-Item $obj, $prx, $sprx -Force -ErrorAction SilentlyContinue

    & $gcc @cfiles ('-DNETPROBE_LEVEL=' + $L) -c $src -o $obj 2> "$out\cc_L$L.log"
    if ($LASTEXITCODE -ne 0) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='FAIL'; LD='-'; PRX=0; SPRX=0; Imports='-' }
        continue
    }
    $libs = @('-lnet_stub','-lfs_stub')
    if ($L -ge 5) { $libs += @('-lhttp_stub','-lhttp_util_stub') }

    & $gcc @ldflags -o $prx $obj @libs 2> "$out\ld_L$L.log"
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $prx)) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='OK'; LD='FAIL'; PRX=0; SPRX=0; Imports='-' }
        continue
    }
    $imp = (& "$sdk\host-win32\ppu\bin\ppu-lv2-strings.exe" $prx |
            Select-String 'sys_libc|sys_fs|sys_net|sysPrxForUser|cellUsbd' |
            ForEach-Object { $_.Line.Trim() } | Sort-Object -Unique) -join ','

    Push-Location $scetool
    & '.\scetool.exe' -0 SELF -1 TRUE -s FALSE -2 0A -3 1070000052000001 -4 01000002 -5 APP `
        -6 0003004000000000 -A 0001000000000000 `
        --self-ctrl-flags 4000000000000000000000000000000000000000000000000000000000000002 `
        -e $prx $sprx 2>$null | Out-Null
    Pop-Location

    $rows += [pscustomobject]@{
        Lvl = $L
        CC = 'OK'
        LD = 'OK'
        PRX = (Get-Item $prx).Length
        SPRX = if (Test-Path $sprx) { (Get-Item $sprx).Length } else { 0 }
        Imports = $imp
    }
}
Pop-Location
$rows | Format-Table -AutoSize
