# Measure how much BearSSL actually lands in a PRX when only the TLS 1.2
# client path is referenced. The archive is ~944 KB, but the linker pulls only
# what probe_start() reaches. This is the number that matters for VSH budget.
$ErrorActionPreference = 'Continue'
$root = 'D:\PS3CDinfoPulgins'
$bs   = 'D:\ps3-dev-main\libs\simple-lib-https\bearssl'
$sdk  = "D:\PS3officialSDK\sdk475\cell"
$tc   = "D:\PS3officialSDK\toolchain\cell"
$out  = "$root\build\_tmp\bearssl_probe"
$tmp  = "$root\_ab\tmp"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
$env:TMPDIR = $tmp; $env:TMP = $tmp; $env:TEMP = $tmp
$env:PATH = "$tc\host-win32\ppu\bin;$sdk\host-win32\sn\bin;$sdk\host-win32\bin;$env:PATH"

$gcc = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$szc = "$tc\host-win32\ppu\bin\ppu-lv2-size.exe"
$inc = @("-I$bs\inc", "-I$sdk\target\ppu\include", "-I$sdk\target\common\include")
$spec = "-specs=$sdk\target\ppu\lib\prxspec.4.1.1"

& $gcc -O2 -w -c "$out\probe.c" -o "$out\probe_main.o" @inc 2> "$out\probe.err"
if ($LASTEXITCODE -ne 0) { Write-Host 'compile failed'; Get-Content "$out\probe.err" | Select-Object -First 12; exit 1 }

Push-Location $out
$ldargs = @('-mprx','-mprx-with-runtime','-Wl,-Map=beartest.map','-o','beartest.prx',
            'probe_main.o','-L.','-lbearssl',"-L$sdk\target\ppu\lib",$spec)
& $gcc @ldargs 2> link.err
$rc = $LASTEXITCODE
Pop-Location
Write-Host "link exit=$rc"
if ($rc -ne 0) { Get-Content "$out\link.err" -Encoding UTF8 | Select-Object -First 20; exit 1 }

Write-Host ("PRX = {0:N0} bytes" -f (Get-Item "$out\beartest.prx").Length)
Write-Host '=== section sizes ==='
& $szc -A "$out\beartest.prx" | Out-String | Write-Host

$text = (Get-Content "$out\beartest.map" -ErrorAction SilentlyContinue | Out-String)
$uniq = [regex]::Matches($text, 'libbearssl\.a\(([^)]+)\)') |
        ForEach-Object { $_.Groups[1].Value } | Sort-Object -Unique
Write-Host ("archive members pulled: {0}" -f $uniq.Count)
$uniq | ForEach-Object { Write-Host "  $_" }
