# Build PolarSSL 1.3.9 with official SDK 4.75. ASCII-only for PS 5.1.
$ErrorActionPreference = 'Continue'
. (Join-Path $PSScriptRoot 'portable_env.ps1')
$pl = Join-Path $RepoRoot 'portlibs/scripts/polarssl-1.3.9'
$out = Join-Path $Ab 'polarssl'
$obj = Join-Path $out 'obj'
New-Item -ItemType Directory -Force -Path $obj | Out-Null
$ar = Join-Path $Tc 'host-win32/ppu/bin/ppu-lv2-ar.exe'
$incs = @('-I',"$pl/include",'-I',"$Sdk/target/ppu/include",'-I',"$Sdk/target/common/include",
    '-nodefaultlibs','-fno-builtin-printf','-fno-builtin-sprintf','-fno-builtin-snprintf','-fno-builtin-vsnprintf',
    '-include',"$RootFwd/include/no_libc.h")
# The plugin supplies its own BIO callbacks in musicbrainz.c.
# Generic POSIX net.c/timing.c require headers unavailable in official SDK 4.75.
$files = @(Get-ChildItem "$pl/library" -Filter *.c | Where-Object { $_.Name -notin @('net.c','timing.c') })
if (-not $files.Count) { throw 'PolarSSL sources missing' }
$objs = @()
foreach ($f in $files) {
    $o = Join-Path $obj ($f.BaseName + '.o')
    & $Gcc -pipe -O2 -w -c $f.FullName -o $o @incs 2> (Join-Path $out ($f.BaseName + '.err'))
    if ($LASTEXITCODE -ne 0) { throw "PolarSSL compilation failed: $($f.Name)" }
    $objs += $o
}
# Create a fresh archive without deleting or reusing an existing archive's members.
$archive = Join-Path $out ('polarssl_' + [guid]::NewGuid().ToString('N') + '.a')
& $ar rcs $archive @objs
if ($LASTEXITCODE -ne 0) { throw 'PolarSSL archive failed' }
Copy-Item $archive (Join-Path $out 'libpolarssl_official.a') -Force
Write-Host "PolarSSL: $($files.Count) units built"
