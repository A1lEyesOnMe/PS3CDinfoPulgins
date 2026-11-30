#!/bin/sh -e
# polarssl-1.3.9 for psl1ght —— 基于 bucanero/ps3libraries 015 脚本修改
# 改动：源码包预置于 archives/，已存在则跳过 wget（避免被阻断的下载源）
VERSION="1.3.9"
CURRENTPATH=`pwd`
PLATFORM="PS3"

## 准备源码包：优先使用 archives/ 下预下载的
if [ ! -f polarssl-${VERSION}.gpl.tgz ] && [ -f ../../archives/polarssl-${VERSION}-gpl.tgz ]; then
  cp ../../archives/polarssl-${VERSION}-gpl.tgz polarssl-${VERSION}.gpl.tgz
fi
if [ ! -f polarssl-${VERSION}.gpl.tgz ]; then
  wget --continue --no-check-certificate -O polarssl-${VERSION}.gpl.tgz \
    https://src.fedoraproject.org/repo/pkgs/polarssl/polarssl-1.3.9-gpl.tgz/48af7d1f0d5de512cbd6dacf5407884c/polarssl-${VERSION}-gpl.tgz
fi

## Unpack the source code.
rm -Rf polarssl-${VERSION} && tar xfvz polarssl-${VERSION}.gpl.tgz && cd polarssl-${VERSION}

## Patch the source code.
echo "Patching net.c and timing.c for compatibility..."
cat ../../patches/polarssl-1.3.9-ipv6.patch | patch -p1
cd library
cat ../../../patches/polarssl-1.3.9-net.patch | patch -p1
cat ../../../patches/polarssl-1.3.9-timing.patch | patch -p1
cd ..

## 裁剪 config.h：只保留 TLS1.2 客户端所需
#   保留：SSL_TLS, TLS1_2, ECP/ECDH/ECDSA, RSA, AES, GCM, CBC, SHA256/512/1/MD5,
#         X509/ASN1/PEM/BASE64/OID, ENTROPY, CTR_DRBG, NET, TIMING, ERROR/DEBUG
#   裁掉：CAMELLIA/BLOWFISH/ARC4/XTEA/DES/RIPEMD160/MD2/MD4/CCM/PADLOCK/SELF_TEST
#         GENPRIME/SSL_CACHE/CERTS/X509_WRITE/ASN1_WRITE/PBKDF2/PKCS5/PKCS12
#         DHE_RSA/全部 PSK/ECJPAKE/DHM，曲线只留 SECP256R1
echo "Trimming config.h for minimal TLS1.2 client..."
CFG=include/polarssl/config.h
for sym in CAMELLIA_C BLOWFISH_C ARC4_C XTEA_C DES_C RIPEMD160_C MD2_C MD4_C \
           CCM_C PADLOCK_C SELF_TEST_C GENPRIME_C SSL_CACHE_C CERTS_C \
           X509_WRITE_C X509_CREATE_C X509_CRT_WRITE_C X509_CSR_WRITE_C \
           PBKDF2_C PKCS5_C PKCS12_C DHM_C \
           KEY_EXCHANGE_DHE_RSA_ENABLED \
           KEY_EXCHANGE_PSK_ENABLED \
           KEY_EXCHANGE_DHE_PSK_ENABLED \
           KEY_EXCHANGE_RSA_PSK_ENABLED \
           KEY_EXCHANGE_ECDHE_PSK_ENABLED \
           KEY_EXCHANGE_ECJPAKE_ENABLED \
           ECJPAKE_C \
           SSL_SRV_C SSL_SRV_SUPPORT_SSLV2_CLIENT_HELLO \
           SSL_PROTO_SSL3 SSL_PROTO_TLS1 SSL_PROTO_TLS1_1 \
           SSL_SESSION_TICKETS SSL_ALPN SSL_MAX_FRAGMENT_LENGTH \
           SSL_TRUNCATED_HMAC SSL_ALERT_MESSAGES \
           X509_CRL_PARSE_C X509_CSR_PARSE_C X509_RSASSA_PSS_SUPPORT \
           X509_CHECK_KEY_USAGE X509_CHECK_EXTENDED_KEY_USAGE \
           PK_WRITE_C PEM_WRITE_C PK_PARSE_EC_EXTENDED \
           CIPHER_MODE_CFB CIPHER_MODE_CTR \
           CIPHER_PADDING_ONE_AND_ZEROS CIPHER_PADDING_ZEROS_AND_LEN \
           CIPHER_PADDING_ZEROS PKCS1_V21 HMAC_DRBG_C \
           ECDSA_DETERMINISTIC ENTROPY_NV_SEED ENTROPY_HARDWARE_ALT \
           ERROR_STRERROR_BC ERROR_STRERROR_DUMMY \
           DEBUG_C FS_IO; do
  sed -i "s/^#define POLARSSL_${sym}\$/\/\/ [trimmed] POLARSSL_${sym}/" $CFG
done
# 曲线：删掉除 SECP256R1 外的所有（含 compressed 变体）
sed -i '/POLARSSL_ECP_DP_.*_ENABLED/{/SECP256R1/!d}' $CFG

cd library

echo "Building polarssl for ${PLATFORM} ${ARCH}"

echo "Patching Makefile..."
sed -i.bak '4d' ${CURRENTPATH}/polarssl-${VERSION}/library/Makefile

export CC=$PS3DEV/ppu/bin/powerpc64-ps3-elf-gcc
export LD=$PS3DEV/ppu/bin/powerpc64-ps3-elf-ld
export CPP=$PS3DEV/ppu/bin/powerpc64-ps3-elf-cpp
export CXX=$PS3DEV/ppu/bin/powerpc64-ps3-elf-g++
export AR=$PS3DEV/ppu/bin/powerpc64-ps3-elf-ar
export AS=$PS3DEV/ppu/bin/powerpc64-ps3-elf-as
export NM=$PS3DEV/ppu/bin/powerpc64-ps3-elf-nm
export CXXCPP=$PS3DEV/ppu/bin/powerpc64-ps3-elf-cpp
export RANLIB=$PS3DEV/ppu/bin/powerpc64-ps3-elf-ranlib
export LDFLAGS="-L$PS3DEV/ppu/powerpc64-ps3-elf/lib -L$PSL1GHT/ppu/lib -L$PS3DEV/portlibs/ppu/lib -lrt -llv2"
export CFLAGS="-I${CURRENTPATH}/polarssl-${VERSION}/include -I$PS3DEV/ppu/powerpc64-ps3-elf/include -I$PSL1GHT/ppu/include -I$PS3DEV/portlibs/ppu/include -mcpu=cell -Os -ffunction-sections -fdata-sections"

echo "Build library..."
${MAKE:-make}

mkdir -p $PS3DEV/portlibs/ppu/lib
cp libpolarssl.a $PS3DEV/portlibs/ppu/lib/libpolarssl.a
cp -R ../include/polarssl $PS3DEV/portlibs/ppu/include/
cp ../LICENSE $PS3DEV/portlibs/ppu/include/polarssl/LICENSE

echo "polarssl build done."
