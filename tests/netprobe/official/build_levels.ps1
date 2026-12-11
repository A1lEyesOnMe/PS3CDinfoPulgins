# Build netprobe L0..L6 with the official PS3 SDK 4.75.
# Prereq: python tools/port_plugin_to_official.py is NOT needed here;
#         run tests/netprobe/official/port_to_official.py for L0-L5 source.
# Layout after 2026-12-09 renumbering:
#   L0 entry+log, L1 thread, L2 socket, L3 connect, L4 send/recv,
#   L5 cellHttp single GET, L6 multi-leg cellHttp probe (netprobe_L6.c)
# NOTE: keep this file ASCII-only (Windows PowerShell 5.1 + UTF-8 no BOM breaks).
$ErrorActionPreference = 'Continue'

$sdk  = 'D:\PS3officialSDK\sdk475\cell'
$tc   = 'D:\PS3officialSDK\toolchain\cell'
$root = 'D:/PS3officialSDK/sdk475/cell'
$ab   = 'D:\PS3CDinfoPulgins\_ab'
$dir  = 'D:\PS3CDinfoPulgins\tests\netprobe\official'
$out  = Join-Path $dir 'out'
$tmpd = Join-Path $ab 'tmp'
New-Item -ItemType Directory -Force -Path $out, $tmpd | Out-Null

$env:TMPDIR = $tmpd; $env:TMP = $tmpd; $env:TEMP = $tmpd
$env:PATH = "$tc\host-win32\ppu\bin;$sdk\host-win32\sn\bin;$sdk\host-win32\bin;$env:PATH"

$gcc   = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$strip = "$sdk\host-win32\bin\ppu-lv2-prx-strip.exe"
$fself = "$sdk\host-win32\bin\make_fself.exe"
$spec  = "-specs=$root/target/ppu/lib/prxspec.4.1.1"

Push-Location $ab
$rows = @()
foreach ($L in 0..6) {
    $src = if ($L -ge 6) { Join-Path $dir 'netprobe_L6.c' } else { Join-Path $dir 'netprobe_off_L0-L6.c' }
    $def = '-DNETPROBE_LEVEL=' + $L
    $obj = Join-Path $out "np_L$L.o"
    $prx = Join-Path $out "netprobe_L$L.prx"
    $sprx = Join-Path $out "netprobe_L$L.sprx"
    Remove-Item $obj, $prx, $sprx -Force -ErrorAction SilentlyContinue

    & $gcc -pipe -c $src -o $obj -I "$sdk\target\ppu\include" -I "$sdk\target\common\include" $def -O2 -Wall 2> (Join-Path $out "cc_L$L.log")
    if ($LASTEXITCODE -ne 0) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='FAIL'; LD='-'; PRX=0; SPRX=0 }
        continue
    }

    $libs = @('-lnet_stub','-lfs_stub','-lc_stub')
    if ($L -ge 5) { $libs += @('-lhttp_stub','-lhttp_util_stub','-lssl_stub') }

    & $gcc -mprx -mprx-with-runtime -save-temps $spec -o $prx $obj -L "$root/target/ppu/lib" @libs 2> (Join-Path $out "ld_L$L.log")
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $prx)) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='OK'; LD='FAIL'; PRX=0; SPRX=0 }
        continue
    }
    & $strip --strip-debug --strip-section-header $prx 2>$null | Out-Null
    & $fself $prx $sprx 2>$null | Out-Null

    $rows += [pscustomobject]@{
        Lvl  = $L
        CC   = 'OK'
        LD   = 'OK'
        PRX  = (Get-Item $prx).Length
        SPRX = if (Test-Path $sprx) { (Get-Item $sprx).Length } else { 0 }
    }
}
Pop-Location
$rows | Format-Table -AutoSize

