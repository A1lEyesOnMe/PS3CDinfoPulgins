#!/bin/sh -e
# libcurl-7.64.1 (+PolarSSL) for psl1ght —— 基于 bucanero/ps3libraries 016 脚本修改
# 改动：源码包/config.guess 预置跳过下载
VERSION=7.64.1

## 准备源码包
if [ ! -f curl-${VERSION}.tar.gz ] && [ -f ../../archives/curl-${VERSION}.tar.gz ]; then
  cp ../../archives/curl-${VERSION}.tar.gz curl-${VERSION}.tar.gz
fi
if [ ! -f curl-${VERSION}.tar.gz ]; then
  wget --continue http://curl.haxx.se/download/curl-${VERSION}.tar.gz
fi

## config.guess/sub：优先用 automake 自带的副本（Ubuntu autotools-dev）
if [ ! -f config.guess ] && [ -f /usr/share/misc/config.guess ]; then
  cp /usr/share/misc/config.guess config.guess
  cp /usr/share/misc/config.sub config.sub
fi
if [ ! -f config.guess ]; then
  wget --continue http://git.savannah.gnu.org/cgit/config.git/plain/config.guess
  wget --continue http://git.savannah.gnu.org/cgit/config.git/plain/config.sub
fi

## Unpack the source code.
rm -Rf curl-${VERSION} && tar xfvz curl-${VERSION}.tar.gz && cd curl-${VERSION}

## Replace config.guess and config.sub
cp ../config.guess ../config.sub .

## Create the build directory.
mkdir build-ppu && cd build-ppu

## Configure the build.
# 裁剪：只保留 HTTP/HTTPS；-Os 减体积；函数/数据分段供链接器 GC
AR="ppu-ar" CC="ppu-gcc" RANLIB="ppu-ranlib" \
  CFLAGS="-O2 -Wall -ffunction-sections -fdata-sections" \
  CXXFLAGS="-I$PSL1GHT/ppu/include -I$PS3DEV/portlibs/ppu/include" \
  CPPFLAGS=" -I$PSL1GHT/ppu/include -I$PS3DEV/portlibs/ppu/include -I$PSL1GHT/ppu/include/net"  \
  LDFLAGS="-L$PSL1GHT/ppu/lib -L$PS3DEV/portlibs/ppu/lib" LIBS="-lnet -lsysutil -lsysmodule -lm " \
  PKG_CONFIG_LIBDIR="$PSL1GHT/ppu/lib/pkgconfig" PKG_CONFIG_PATH="$PS3DEV/portlibs/ppu/lib/pkgconfig" \
     ../configure   --prefix="$PS3DEV/portlibs/ppu"  --host="powerpc64-ps3-elf"  \
          --disable-threaded-resolver --disable-ipv6 \
          --includedir="$PS3DEV/portlibs/ppu/include"   --libdir="$PS3DEV/portlibs/ppu/lib" --without-ssl --with-polarssl="$PS3DEV/portlibs/ppu/include/polarssl" --with-ca-bundle="/usr/ssl/certs/ca-bundle.crt" \
          --disable-manual --disable-verbose \
          --disable-cookies --disable-dateparse --disable-progress-meter \
          --disable-doh --without-libpsl --without-nghttp2 --without-brotli --without-libidn2 \
          --disable-ftp --disable-ftps --disable-file --disable-telnet --disable-tftp \
          --disable-ldap --disable-ldaps --disable-dict --disable-gopher \
          --disable-imap --disable-pop3 --disable-smtp --disable-rtsp --disable-smb \
          --without-libssh2 --without-librtmp

## Compile and install.
${MAKE:-make} -j4 && ${MAKE:-make} install

echo "libcurl build done."
