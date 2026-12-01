#!/bin/bash
# 用本地 Docker 工具链镜像 ps3dev-toolchain 编译本项目
# 用法: ./docker-build.sh
# 镜像由项目内 Dockerfile 构建: docker build -t ps3dev-toolchain .
set -e

IMAGE="${1:-ps3dev-toolchain}"

# Git Bash 下禁用路径转换；挂载项目根目录到容器 /build 执行 make
MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' docker run --rm \
  -v "$(pwd):/build" \
  -w /build \
  "$IMAGE" \
  bash -lc 'make -B'

echo "=============================================="
echo "构建产物:"
ls -lh ps3_cd_info_plugin.sprx ps3_cd_info_plugin.elf 2>/dev/null || true
