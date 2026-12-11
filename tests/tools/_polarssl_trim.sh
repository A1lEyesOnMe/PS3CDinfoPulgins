#!/bin/sh
set -u
INC=/opt/ps3dk/ps3dev/portlibs/ppu/include/polarssl
LIB=/opt/ps3dk/ps3dev/portlibs/ppu/lib/libpolarssl.a
NM=/opt/ps3dk/ps3dev/ppu/bin/ppu-nm

echo "== 被裁掉的条目数（config.h 里的 [trimmed] 标记）"
grep -c '\[trimmed\]' $INC/config.h

echo "== 关键能力开关的实际状态"
for k in SSL_TLS SSL_CLI_C KEY_EXCHANGE_RSA_ENABLED KEY_EXCHANGE_ECDHE_RSA_ENABLED \
         KEY_EXCHANGE_DHE_RSA_ENABLED SSL_PROTO_TLS1_2 SSL_PROTO_TLS1_1 SSL_SRV_C \
         SSL_SESSION_TICKETS HAVE_ALPN X509_CRL_PARSE_C GCM_C AES_C RSA_C ECDSA_C \
         ECDH_C ECP_C SHA256_C MD5_C SELF_TEST_C SSL_CACHE_C DHM_C; do
    line=$(grep -E "^(// \[trimmed\] )?#define POLARSSL_${k}\$" $INC/config.h | head -1)
    printf '  %-34s %s\n' "$k" "${line:-（未找到）}"
done

echo "== 启用的椭圆曲线"
grep -E '^#define POLARSSL_ECP_DP_' $INC/config.h | sed 's/^/  /'

echo "== 被裁功能的符号是否真的没了（应全为 0）"
for s in camellia_setkey_enc blowfish_setkey arc4_setup xtea_setkey \
         dhm_calc_secret ssl_cache_init pkcs12_parse x509write_crt_init \
         ssl_parse_client_hello entropy_nv_seed ssl_session_reset_int \
         ripemd160_init md2_init md4_init des_setkey_enc; do
    n=$($NM $LIB 2>/dev/null | grep -c " T ${s}\$" || true)
    printf '  %-28s exports=%s\n' "$s" "$n"
done

echo "== 仍存在的关键符号（必须为 1）"
for s in ssl_handshake ssl_parse_certificate mpi_exp_mod ecdsa_verify \
         aes_encrypt gcm_auth_decrypt sha256 ctr_drbg_random ssl_set_ciphersuites; do
    n=$($NM $LIB 2>/dev/null | grep -cE " [TW] ${s}\$" || true)
    printf '  %-28s present=%s\n' "$s" "$n"
done

echo "== 体积"
ls -l $LIB | awk '{print "  libpolarssl.a="$5}'
$NM $LIB 2>/dev/null | grep -c ' T ' | sed 's/^/  导出函数数=/'
