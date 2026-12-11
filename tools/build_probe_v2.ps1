# Build netprobe_v2.c levels 0..6 with the official PS3 SDK 4.75.
# Prereq: D:\PS3officialSDK\sdk475\cell (SCE_PS3_ROOT) and D:\PS3officialSDK\toolchain\cell.
# Keep this file ASCII-only: Windows PowerShell 5.1 misreads UTF-8 without BOM.
$ErrorActionPreference = 'Continue'

$sdk  = 'D:\PS3officialSDK\sdk475\cell'
$tc   = 'D:\PS3officialSDK\toolchain\cell'
$root = 'D:/PS3officialSDK/sdk475/cell'
$ab   = 'D:\PS3CDinfoPulgins\build\_tmp'
$src  = 'D:\PS3CDinfoPulgins\tests\netprobe\netprobe_v2.c'
$out  = 'D:\PS3CDinfoPulgins\tests\netprobe\v2_out'
$tmp  = Join-Path $ab 'tmp'
New-Item -ItemType Directory -Force -Path $out, $tmp | Out-Null

$env:TMPDIR = $tmp; $env:TMP = $tmp; $env:TEMP = $tmp
$env:PATH = "$tc\host-win32\ppu\bin;$sdk\host-win32\sn\bin;$sdk\host-win32\bin;$env:PATH"

$gcc   = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$strip = "$sdk\host-win32\bin\ppu-lv2-prx-strip.exe"
$fself = "$sdk\host-win32\bin\make_fself.exe"
$spec  = "-specs=$root/target/ppu/lib/prxspec.4.1.1"

$incs = @('-pipe','-O2','-Wall',
          '-I',"$sdk\target\ppu\include",
          '-I',"$sdk\target\common\include")

Push-Location $ab
$rows = @()
foreach ($L in 0..6) {
    $obj  = "$out\np_v2_L$L.o"
    $prx  = "$out\netprobe_v2_L$L.prx"
    $sprx = "$out\netprobe_v2_L$L.sprx"
    Remove-Item $obj, $prx, $sprx -Force -ErrorAction SilentlyContinue

    & $gcc @incs ('-DNETPROBE_LEVEL=' + $L) -c $src -o $obj 2> "$out\cc_L$L.log"
    if ($LASTEXITCODE -ne 0) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='FAIL'; LD='-'; PRX=0; SPRX=0 }
        continue
    }
    $libs = @('-lnet_stub','-lfs_stub','-lc_stub')
    if ($L -ge 5) { $libs += @('-lhttp_stub','-lhttp_util_stub','-lssl_stub') }

    & $gcc -mprx -mprx-with-runtime -save-temps $spec -o $prx $obj -L "$root/target/ppu/lib" @libs 2> "$out\ld_L$L.log"
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $prx)) {
        $rows += [pscustomobject]@{ Lvl=$L; CC='OK'; LD='FAIL'; PRX=0; SPRX=0 }
        continue
    }
    # keep the unstripped PRX for disassembly; strip a copy for signing
    $stripped = "$out\netprobe_v2_L$L.stripped.prx"
    Copy-Item $prx $stripped -Force
    & $strip --strip-debug --strip-section-header $stripped 2>$null | Out-Null
    & $fself $stripped $sprx 2>$null | Out-Null
    Remove-Item $stripped -Force -ErrorAction SilentlyContinue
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
