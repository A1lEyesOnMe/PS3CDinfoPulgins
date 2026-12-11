# Rebuild upstream simple-cd-info with the official SDK 4.75 and sign it with the
# same scetool line as common/prx.targets, then compare against the prebuilt one.
# Definitive flags come from the vcxproj + ps3.targets:
#   -DSN_TARGET_PS3 -DNDEBUG -D__GCC__ -DBUILD_NAME=.. -DBUILD_STAMP=..
#   -nodefaultlibs -fno-builtin-printf/sprintf/snprintf/vsnprintf
#   link: -mprx -zgenprx -zgenstub -Wl,--strip-unused-data
# Quoted -D values are passed through a gcc response file to dodge shell quoting.
$ErrorActionPreference = 'Continue'

$sdk  = 'D:\PS3officialSDK\sdk475\cell'
$tc   = 'D:\PS3officialSDK\toolchain\cell'
$root = 'D:/PS3officialSDK/sdk475/cell'
$repo = 'D:\ps3-dev-main'
$ab   = 'D:\PS3CDinfoPulgins\_ab'
$out  = Join-Path $ab 'upstream_build'
$tmp  = Join-Path $ab 'tmp'
New-Item -ItemType Directory -Force -Path $out, $tmp | Out-Null

$env:TMPDIR = $tmp; $env:TMP = $tmp; $env:TEMP = $tmp
$env:PATH = "$tc\host-win32\ppu\bin;$sdk\host-win32\sn\bin;$sdk\host-win32\bin;$env:PATH"

$gcc = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$ar  = "$tc\host-win32\ppu\bin\ppu-lv2-ar.exe"

# --- response file with the common flags (includes BUILD_NAME / BUILD_STAMP) ---
$rsp = Join-Path $out 'common.rsp'
$hdr = Join-Path $out 'build_info.h'
@'
#define BUILD_NAME  "simple-cd-info"
#define BUILD_STAMP "0-unknown"
'@ | Set-Content -LiteralPath $hdr -Encoding ASCII
@(
  '-O2'
  '-DSN_TARGET_PS3'
  '-DNDEBUG'
  '-D__GCC__'
  '-nodefaultlibs'
  '-fno-builtin-printf'
  '-fno-builtin-sprintf'
  '-fno-builtin-snprintf'
  '-fno-builtin-vsnprintf'
) | Set-Content -LiteralPath $rsp -Encoding ASCII
Add-Content -LiteralPath $rsp -Value ('-include ' + $hdr.Replace('\','/'))

function Build-Lib($name, $srcdir, $incdirs, $extraRsp) {
    $objdir = Join-Path $out $name
    New-Item -ItemType Directory -Force -Path $objdir | Out-Null
    $incs = @()
    foreach ($i in $incdirs) { $incs += @('-I', $i) }
    $incs += @('-I', "$sdk\target\ppu\include", '-I', "$sdk\target\common\include")

    $ok = 0; $bad = @()
    foreach ($f in (Get-ChildItem $srcdir -Filter *.c)) {
        $o = Join-Path $objdir ($f.BaseName + '.o')
        $args = @('-pipe', "@$rsp") + $extraRsp + $incs + @('-c', $f.FullName, '-o', $o)
        & $gcc @args 2> (Join-Path $objdir ($f.BaseName + '.err'))
        if ($LASTEXITCODE -eq 0) { $ok++ } else { $bad += $f.BaseName }
    }
    Write-Host ("{0}: ok={1} fail={2}" -f $name, $ok, $bad.Count)
    if ($bad.Count) { Write-Host ("  failed: " + ($bad -join ', ')); return $null }
    $lib = Join-Path $out ("lib" + $name + ".a")
    Remove-Item $lib -Force -ErrorAction SilentlyContinue
    & $ar rcs $lib (Get-ChildItem $objdir -Filter *.o | ForEach-Object { $_.FullName })
    return $lib
}

$libPlugin = Build-Lib 'simple-lib-plugin' "$repo\libs\simple-lib-plugin\src" `
    @("$repo\libs\simple-lib-plugin\include", "$repo\libs\simple-lib-core\include") @()
$libCore = Build-Lib 'simple-lib-core' "$repo\libs\simple-lib-core\src" `
    @("$repo\libs\simple-lib-core\include") @('-ffunction-sections','-fdata-sections')
if (-not $libPlugin -or -not $libCore) { Write-Host 'library build failed'; exit 1 }

# --- plugin objects ---
$pobj = Join-Path $out 'plugin'
New-Item -ItemType Directory -Force -Path $pobj | Out-Null
$plugInc = @('-I', "$repo\plugins\simple-cd-info\include",
             '-I', "$repo\libs\simple-lib-plugin\include",
             '-I', "$repo\libs\simple-lib-core\include",
             '-I', "$sdk\target\ppu\include", '-I', "$sdk\target\common\include")
$badp = @()
foreach ($f in (Get-ChildItem "$repo\plugins\simple-cd-info\src" -Filter *.c)) {
    $o = Join-Path $pobj ($f.BaseName + '.o')
    $args = @('-pipe', "@$rsp") + $plugInc + @('-c', $f.FullName, '-o', $o)
    & $gcc @args 2> (Join-Path $pobj ($f.BaseName + '.err'))
    if ($LASTEXITCODE -ne 0) { $badp += $f.BaseName }
}
Write-Host ("plugin: fail={0}" -f $badp.Count)
if ($badp.Count) { Write-Host ("  failed: " + ($badp -join ', ')); exit 1 }

# --- link ---
# link in the vcxproj ClCompile order, not alphabetical
$order = @('prx','toc','cddb','amg-response','lookup','port-patch')
$objs = @()
foreach ($n in $order) { $objs += (Join-Path $pobj ($n + '.o')) }
$spec = "-specs=$root/target/ppu/lib/prxspec.4.1.1"
Push-Location $ab
& $gcc '-mprx' '-save-temps' $spec '-L' "$root/target/ppu/lib" '-Wl,-zgenprx' '-Wl,-zgenstub' '-Wl,--strip-unused-data' `
    '-o' 'simple_cd_info_ours.prx' @objs `
    $libPlugin $libCore `
    "$sdk\target\ppu\lib\libm.a" `
    "$sdk\target\ppu\lib\libio_stub.a" `
    "$sdk\target\ppu\lib\liblv2_stub.a" `
    "$sdk\target\ppu\lib\libfs_stub.a" `
    "$sdk\target\ppu\lib\libc_stub.a" `
    "$sdk\target\ppu\lib\libnet_stub.a" `
    "$sdk\target\ppu\lib\libhttp_stub.a" `
    "$sdk\target\ppu\lib\libhttp_util_stub.a" `
    "$sdk\target\ppu\lib\librtc_stub.a" `
    "$repo\libs\libvshmain_export_stub.a" `
    2> "$out\link.err"
$rc = $LASTEXITCODE
Pop-Location

if ($rc -ne 0 -or -not (Test-Path "$ab\simple_cd_info_ours.prx")) {
    Write-Host 'link failed'
    Get-Content "$out\link.err" | Select-String 'undefined reference|error|cannot find' | Select-Object -First 12
    exit 1
}
$prxLen = (Get-Item "$ab\simple_cd_info_ours.prx").Length
Write-Host ("link OK: PRX " + $prxLen + " bytes")

# --- sign exactly like prx.targets ---
Push-Location "$repo\tools\scetool"
& '.\scetool.exe' -0 SELF -1 TRUE -s FALSE -2 0A -3 1070000052000001 -4 01000002 -5 APP `
    -6 0003004000000000 -A 0001000000000000 `
    --self-ctrl-flags 4000000000000000000000000000000000000000000000000000000000000002 `
    -e "$ab\simple_cd_info_ours.prx" "$ab\simple_cd_info_ours.sprx" 2> "$out\scetool.err"
$sc = $LASTEXITCODE
Pop-Location
Write-Host ("scetool rc=" + $sc)
if (Test-Path "$ab\simple_cd_info_ours.sprx") {
    Write-Host ("SPRX " + (Get-Item "$ab\simple_cd_info_ours.sprx").Length + " bytes")
} else {
    Get-Content "$out\scetool.err" | Select-Object -First 8
}




