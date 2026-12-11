# Measure PolarSSL per-function stack frames by reading the PPU prologue.
#
# This toolchain's GCC has no -fstack-usage, so read the frame size straight
# out of the machine code: on PowerPC the prologue does
#     stdu r1, -FRAME(r1)
# which both allocates the frame and chains the back pointer. Parsing that
# immediate gives the exact frame size the compiler reserved.
#
# Purpose: main.c passes 0x4000 (16 KB) to sys_ppu_thread_create while the
# comment above it claims 0x10000. If the handshake chain sums past 16 KB,
# the worker overflows and dies silently -- matching the r25/r26 symptom.

$ErrorActionPreference = 'Continue'
$root = 'D:\PS3CDinfoPulgins'
$pl   = "$root\portlibs\scripts\polarssl-1.3.9"
$sdk  = "D:\PS3officialSDK\sdk475\cell"
$tc   = "D:\PS3officialSDK\toolchain\cell"
$out  = "$root\build\_tmp\stack_probe"
$tmp  = "$root\_ab\tmp"
New-Item -ItemType Directory -Force -Path $out | Out-Null
$env:TMPDIR = $tmp; $env:TMP = $tmp; $env:TEMP = $tmp

$gcc  = "$tc\host-win32\ppu\bin\ppu-lv2-gcc.exe"
$objd = "$tc\host-win32\ppu\bin\ppu-lv2-objdump.exe"
$inc  = @("-I$pl\include", "-I$sdk\target\ppu\include", "-I$sdk\target\common\include",
          '-include', "$root/include/no_libc.h")

$units = @('ssl_tls','ssl_srv','ssl_cli','x509_crt','x509','asn1parse','rsa','bignum',
           'sha1','sha256','sha512','md5','md','aes','gcm','ctr_drbg','entropy','cipher',
           'cipher_wrap','base64','oid','asn1write','pk','pk_wrap','ecp','ecp_curves','ecdh','ecdsa')

$ok = 0; $fail = @(); $objs = @()
foreach ($u in $units) {
    $src = "$pl\library\$u.c"
    if (-not (Test-Path $src)) { $fail += $u; continue }
    $o = "$out\$u.o"
    & $gcc -O2 -w -c $src -o $o @inc 2>$null
    if ($LASTEXITCODE -eq 0) { $ok++; $objs += $o } else { $fail += $u }
}
Write-Host ("compiled ok={0} fail=[{1}]" -f $ok, ($fail -join ','))

# Parse objdump: track current function label, capture the first stdu frame.
$frames = @{}
foreach ($o in $objs) {
    $txt = & $objd -d $o 2>$null | Out-String
    $cur = $null
    foreach ($line in ($txt -split "`r?`n")) {
        if ($line -match '^[0-9a-f]+ <\.?([A-Za-z_][A-Za-z0-9_.]*)>:') {
            $cur = $Matches[1]
            if (-not $frames.ContainsKey($cur)) { $frames[$cur] = 0 }
            continue
        }
        if ($cur -and $frames[$cur] -eq 0) {
            # stdu r1,-0xNN(r1)   or stdu r1,-NN(r1)
            if ($line -match 'stdu\s+r1\s*,\s*-?(0x[0-9a-fA-F]+|\d+)\s*\(\s*r1\s*\)') {
                $v = $Matches[1]
                $n = if ($v.StartsWith('0x')) { [Convert]::ToInt32($v, 16) } else { [int]$v }
                $frames[$cur] = $n
            }
        }
    }
}

Write-Host ''
Write-Host '=== largest stack frames ==='
$frames.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 20 |
    ForEach-Object { "{0,7}  {1}" -f $_.Value, $_.Key } | Write-Output

Write-Host ''
Write-Host '=== handshake call chain ==='
$chain = @('ssl_handshake','ssl_parse_certificate','ssl_parse_server_hello',
           'ssl_parse_server_key_exchange','ssl_write_hash','ssl_calc_finished',
           'x509_crt_verify','x509_crt_verify_with_profile','x509_crt_verify_chain',
           'x509_crt_check_signature','x509_name_cmp','pk_verify','pk_parse_subject_pubkey',
           'rsa_pkcs1_verify','mpi_exp_mod','mpi_montmul','mpi_read_binary',
           'sha256_process','sha256_update','gcm_mult','gcm_auth_decrypt',
           'aes_crypt_ecb','aes_setkey_enc','ctr_drbg_random','md_process')
$sum = 0
foreach ($c in $chain) {
    $hit = $frames.GetEnumerator() | Where-Object { $_.Key -like "$c*" } |
           Sort-Object Value -Descending | Select-Object -First 1
    if ($hit) {
        $sum += $hit.Value
        "{0,-30} {1,7}" -f $hit.Key, $hit.Value | Write-Output
    } else {
        "{0,-30} {1,7}" -f $c, '(absent)' | Write-Output
    }
}
Write-Host ''
Write-Host ("sum of one frame per chain level = {0} bytes" -f $sum)
Write-Host ("worker stack passed in main.c     = 16384 bytes (0x4000)")
Write-Host ("comment claims it should be       = 65536 bytes (0x10000)")
