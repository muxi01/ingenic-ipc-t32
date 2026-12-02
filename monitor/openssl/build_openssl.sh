#!/bin/bash
set -euo pipefail

# =============================================================================
# OpenSSL 1.1.1w 交叉编译脚本
#
# 目标设备  : 君正 T32 IPC 监控设备 (MIPS32r2 小端, uClibc)
# 工具链前缀: mips-linux-uclibc-gnu-
# 安装目录  : ../official/install (相对工程根目录 baby_monitor)
#
# 用法:
#   ./build_openssl.sh
#
# 可用环境变量覆盖默认值:
#   TOOLCHAIN_DIR  交叉编译工具链根目录
#   CROSS_PREFIX   交叉编译工具链前缀
#   INSTALL_DIR    安装目录
# =============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$PROJECT_ROOT/../toolchain/r3.3.7-glibc-mxu2-cve2}"
CROSS_PREFIX="${CROSS_PREFIX:-mips-linux-uclibc-gnu-}"
INSTALL_DIR="${INSTALL_DIR:-$PROJECT_ROOT/../official/install}"

SRC_TARBALL="$SCRIPT_DIR/openssl-1.1.1w.tar.gz"
SRC_DIR="$SCRIPT_DIR/openssl-1.1.1w"

export PATH="$TOOLCHAIN_DIR/bin:$PATH"

echo "=============================================="
echo " 工具链目录 : $TOOLCHAIN_DIR"
echo " 工具链前缀 : $CROSS_PREFIX"
echo " 安装目录   : $INSTALL_DIR"
echo " 源码包     : $SRC_TARBALL"
echo "=============================================="

if [ ! -x "$TOOLCHAIN_DIR/bin/${CROSS_PREFIX}gcc" ]; then
    echo "错误: 未找到交叉编译器 ${CROSS_PREFIX}gcc" >&2
    echo "请检查 TOOLCHAIN_DIR 或 CROSS_PREFIX 是否正确。" >&2
    exit 1
fi

if [ ! -f "$SRC_TARBALL" ]; then
    echo "错误: 未找到源码包 $SRC_TARBALL" >&2
    exit 1
fi

if [ ! -f "$SRC_DIR/Configure" ]; then
    echo "==> 解压源码包: $SRC_TARBALL"
    tar xzf "$SRC_TARBALL" -C "$SCRIPT_DIR"
fi

cd "$SRC_DIR"

echo "==> 配置 OpenSSL"
./Configure linux-mips32 \
    --cross-compile-prefix="$CROSS_PREFIX" \
    --prefix="$INSTALL_DIR" \
    --openssldir="$INSTALL_DIR/ssl" \
    -march=mips32r2 \
    -DL_ENDIAN \
    no-tests \
    no-async

echo "==> 清理旧构建产物"
make clean

echo "==> 编译 (并行任务数: $(nproc))"
make -j"$(nproc)"

echo "==> 安装到 $INSTALL_DIR"
make install

echo "=============================================="
echo " OpenSSL 交叉编译安装完成"
echo " 头文件 : $INSTALL_DIR/include/openssl"
echo " 库文件 : $INSTALL_DIR/lib"
echo " 可执行 : $INSTALL_DIR/bin/openssl"
echo " 配置目录: $INSTALL_DIR/ssl"
echo "=============================================="