# PS3 PPU 工具链构建镜像
# 基于官方 ps3toolchain 从源码编译，避免拉取被网络阻断的大型 Docker 镜像
#
# 镜像演进记录（仅在工具链/依赖变化时重建，插件源码更新只需 docker run）：
#   0.0.1-0.0.2  portlibs 含 libcurl-7.64.1（配置裁剪）
#   0.0.3        弃用 curl，portlibs 只保留 PolarSSL 1.3.9（016 脚本留作回退）
#   0.0.4        libnet 裁剪 IANAports 端口表（971K→47K）
#   0.0.5-      镜像无变化
FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive

# 使用阿里云 apt 加速（基础镜像无 ca-certificates，先用 http，apt 自带包签名校验）
RUN sed -i 's|http://archive.ubuntu.com|http://mirrors.aliyun.com|g; s|http://security.ubuntu.com|http://mirrors.aliyun.com|g; s|http://cn.archive.ubuntu.com|http://mirrors.aliyun.com|g' /etc/apt/sources.list

# 安装 ps3toolchain 编译所需依赖
# （CI 的 .github/workflows/build.yml 不走此路径：它用 bucanero 的预编译工具链包）
RUN apt-get update && apt-get install -y \
    build-essential git wget curl python3 python3-dev python-is-python3 \
    libgmp-dev libmpfr-dev libmpc-dev libssl-dev zlib1g-dev \
    texinfo bison flex autoconf automake libtool libelf-dev \
    libncurses-dev pkg-config cmake patch xz-utils file sudo libtool-bin \
    && rm -rf /var/lib/apt/lists/*

ENV PS3DEV=/usr/local/ps3dev
ENV PSL1GHT=/usr/local/ps3dev
ENV PATH=/usr/local/ps3dev/bin:/usr/local/ps3dev/ppu/bin:/usr/local/ps3dev/spu/bin:$PATH

# 克隆并编译工具链
RUN git clone --depth 1 https://github.com/ps3dev/ps3toolchain.git /ps3toolchain

# 注入预下载的源码包（国内镜像获取，sha256 已与官方 archives.txt 核对一致）
# download.sh 检测到 archives/ 下已有文件且校验通过时会跳过下载
COPY tarballs/ /ps3toolchain/archives/

WORKDIR /ps3toolchain

# 分层构建：只构建 1-8 步（PPU/SPU 工具链 + PSL1GHT）
# 跳过 009-ps3libraries 及后续步骤——本项目编译 SPRX 插件不需要这些附加图形库
RUN ./toolchain.sh 1 2 3 4
RUN ./toolchain.sh 5 6 7 8

# portlibs：PolarSSL 1.3.9（裸 TLS1.2 客户端，已裁剪 config）
# 源码包已预置于 portlibs/archives/，构建脚本适配为离线优先
# （旧方案 libcurl-7.64.1 已弃用：脚本保留在 portlibs/scripts/016 供回退）
RUN mkdir -p $PS3DEV/portlibs/ppu/include $PS3DEV/portlibs/ppu/lib
COPY portlibs/ /portlibs/
RUN cd /portlibs/scripts && chmod +x *.sh && ./015-polarssl-1.3.9.sh

# 裁剪 PSL1GHT libnet：删掉 socket.c 里的 getservbyport 及 IANAports 端口表
# （单张 348KB 静态表 + 73KB 字符串，用不到；保留其余 socket/poll/gethostbyname）
RUN SOCK=/ps3toolchain/build/psl1ght/ppu/sprx/libnet/socket.c && \
    head -n 423 "$SOCK" > "$SOCK.trimmed" && mv "$SOCK.trimmed" "$SOCK" && \
    cd /ps3toolchain/build/psl1ght/ppu/sprx/libnet && \
    make clean >/dev/null 2>&1; \
    make 2>&1 | tail -5; \
    cp lib/ppu/libnet.a $PSL1GHT/ppu/lib/libnet.a && \
    echo "libnet trimmed: $(stat -c%s $PSL1GHT/ppu/lib/libnet.a) bytes"

# 编译工作目录（挂载项目）
WORKDIR /build
CMD ["bash", "-lc", "make -B"]
