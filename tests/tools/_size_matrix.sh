#!/bin/sh
# 量各开关下的 sprx 体积，并看 PolarSSL/业务符号是否还在产物里。
set -u
export PS3DEV=/opt/ps3dk/ps3dev
export PS3DK_SDK=/opt/ps3dk/ps3-sdk-v0.31.0-windows-x86_64
export PS3DK_TOOLBIN=/opt/ps3dk/ps3-sdk-tools-v0.31.0-linux-x86_64/bin
export PS3DK="$PS3DK_SDK"
export PATH="$PS3DEV/bin:$PS3DEV/ppu/bin:$PS3DK_TOOLBIN:$PATH"
cd /build || exit 1

one() {
    label="$1"; shift
    rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx module.elf module.prx
    make -B "$@" > /tmp/sz.log 2>&1
    rc=$?
    sz=$(ls -l ps3_cd_info_plugin.sprx 2>/dev/null | awk '{print $5}')
    elf=$(ls -l ps3_cd_info_plugin.elf 2>/dev/null | awk '{print $5}')
    # 产物里是否还含 TLS 实现符号
    ssl=$(grep -acE 'ssl_handshake|ctr_drbg_random' /tmp/sz.log 2>/dev/null || true)
    prx=$(ls -l module.prx 2>/dev/null | awk '{print $5}')
    printf '  %-34s rc=%s sprx=%s elf=%s prx=%s\n' "$label" "$rc" "${sz:-缺失}" "${elf:-缺失}" "${prx:-缺失}"
}

echo "== 体积 vs 开关 =="
one "默认（完整插件）"
one "PROBE_LEVEL=1（只写日志）"        ENABLE_PROBE_LEVEL=1
one "PROBE_LEVEL=2（只起 worker）"     ENABLE_PROBE_LEVEL=2
one "PROBE_LEVEL=3"                   ENABLE_PROBE_LEVEL=3
one "SAFE_MODE=1（运行期不补丁）"       ENABLE_SAFE_MODE=1
one "PROBE_ONLY=1"                    ENABLE_PROBE_ONLY=1
one "默认（再来一次，验可复现）"

echo "== 默认产物里的 TLS 符号（判定 PolarSSL 是否被链进来）=="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B > /tmp/sz2.log 2>&1
/opt/ps3dk/ps3dev/ppu/bin/ppu-nm module.elf 2>/dev/null | grep -cE ' ssl_handshake| ctr_drbg_random' | sed 's/^/  hit=/'
echo "== PROBE_LEVEL=1 产物里的 TLS 符号 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B ENABLE_PROBE_LEVEL=1 > /tmp/sz3.log 2>&1
/opt/ps3dk/ps3dev/ppu/bin/ppu-nm module.elf 2>/dev/null | grep -cE ' ssl_handshake| ctr_drbg_random' | sed 's/^/  hit=/'
echo "== 恢复默认 =="
rm -rf build ps3_cd_info_plugin.elf ps3_cd_info_plugin.sprx
make -B > /tmp/build.log 2>&1
echo "  rc=$?  warn=$(grep -cE 'warning:|error:' /tmp/build.log || true)"
