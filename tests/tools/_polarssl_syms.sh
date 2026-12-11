#!/bin/sh
set -u
LIB=/opt/ps3dk/ps3dev/portlibs/ppu/lib/libpolarssl.a
NM=/opt/ps3dk/ps3dev/ppu/bin/ppu-nm

echo "== 符号类型分布"
$NM --defined-only "$LIB" 2>/dev/null | awk 'NF==3 {print $2}' | sort | uniq -c | sort -rn | head -8

echo "== 关键符号存在性（grep 全部行，不限类型）"
check() {
    n=$($NM "$LIB" 2>/dev/null | grep -cE "[[:space:]]$1\$")
    printf '  %-26s %s\n' "$1" "$n"
}
for s in ssl_handshake ssl_parse_certificate mpi_exp_mod ecdsa_verify \
         aes_encrypt gcm_auth_decrypt sha256 ctr_drbg_random ssl_set_ciphersuites \
         ssl_parse_server_key_exchange; do check "$s"; done

echo "== 被裁功能的符号（应为 0）"
for s in camellia_setkey_enc blowfish_setkey arc4_setup dhm_calc_secret \
         ssl_cache_init pkcs12_parse x509write_crt_init ssl_parse_client_hello \
         des_setkey_enc ripemd160_init; do check "$s"; done

echo "== ssl_ciphersuites 里还剩下哪些套件（源码里生效的条件）"
SRC=$(find /opt/ps3dk/ps3dev -maxdepth 1 -type d -name 'polarssl*' 2>/dev/null | head -1)
echo "  源码目录: ${SRC:-未保留}"
