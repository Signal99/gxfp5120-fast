#!/bin/bash
# ============================================================================
# 从源码重建含 gxfp5120 驱动的 libfprint
#
# 用法：
#     ./build-libfprint.sh /path/to/libfprint-1.94.9 [输出目录]
#
# 前置条件（Deepin 25 下）：
#   sudo apt install meson ninja-build pkg-config gcc g++ \
#        libglib2.0-dev libgirepository1.0-dev libusb-1.0-0-dev \
#        libssl-dev libudev-dev libpixman-1-dev zlib1g-dev \
#        libgudev-1.0-dev libnss3-dev libcairo2-dev \
#        libblkid-dev libsepol-dev libsystemd-dev
#   （libfprint 1.94.9 的完整依赖以 meson setup 报错为准）
#
# 说明：
#   * 构建目录必须放在纯 ASCII 路径（本脚本自动使用 /tmp/...），
#     否则 meson/pkg-config 在中文路径下会报 UTF-8 解析错误；
#   * 脚本会在 libfprint 源码副本上应用 meson 集成改动（不修改原目录）；
#   * 产物：<输出目录>/libfprint-2.so.2.0.0（可交给安装包 install-driver.sh 使用，
#     需重命名/校验后放入安装包目录）。
# ============================================================================
set -e

SRC=${1:?用法: $0 /path/to/libfprint-1.94.9 [输出目录]}
OUT=${2:-$PWD/out}
# 脚本身处 tools/，仓库根目录为其上一级；驱动源码在 driver/
DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
DRVDIR="$DIR/driver"

[ -d "$SRC" ] || { echo "libfprint 源码目录不存在：$SRC"; exit 1; }
[ -d "$DRVDIR" ] || { echo "缺少驱动源码：$DRVDIR"; exit 1; }

WORK=$(mktemp -d /tmp/gxfp5120-build.XXXXXX)
trap 'rm -rf "$WORK"' EXIT

echo ">> 复制源码到 ASCII 工作目录 $WORK"
cp -a "$SRC" "$WORK/src"
cp -a "$DRVDIR" "$WORK/src/libfprint/drivers/gxfp5120"

echo ">> 应用 meson 集成（幂等）"
python3 - "$WORK/src" <<'PY'
import sys, os
base = sys.argv[1]

p = os.path.join(base, 'meson.build')
s = open(p, encoding='utf-8').read()
if 'gxfp5120' not in s:
    s = s.replace("spi_drivers = [\n    'elanspi',",
                  "spi_drivers = [\n    'elanspi',\n    'gxfp5120',", 1)
    s = s.replace("driver_helper_mapping = {",
                  "driver_helper_mapping = {\n    'gxfp5120' : [ 'openssl' ],", 1)
    open(p, 'w', encoding='utf-8').write(s)
    print("   meson.build: 已插入 spi_drivers / driver_helper_mapping")
else:
    print("   meson.build: 已包含 gxfp5120，跳过")

p = os.path.join(base, 'libfprint', 'meson.build')
s = open(p, encoding='utf-8').read()
if 'gxfp5120' not in s:
    block = ("    'gxfp5120' :\n"
             "        [ 'drivers/gxfp5120/gxfp5120.c',\n"
             "          'drivers/gxfp5120/g5120_transport.c',\n"
             "          'drivers/gxfp5120/native.c',\n"
             "          'drivers/gxfp5120/g5120_image.c',\n"
             "          'drivers/gxfp5120/g5120_match.c' ],\n")
    s = s.replace("driver_sources = {\n", "driver_sources = {\n" + block, 1)
    open(p, 'w', encoding='utf-8').write(s)
    print("   libfprint/meson.build: 已插入 driver_sources")
else:
    print("   libfprint/meson.build: 已包含 gxfp5120，跳过")
PY

cd "$WORK/src"
echo ">> meson setup"
LC_ALL=C.UTF-8 LANG=C.UTF-8 meson setup _b \
  -Ddrivers=default -Dintrospection=false -Ddoc=false \
  -Dgtk-examples=false -Dinstalled-tests=false -Dudev_rules=disabled \
  --prefix=/usr --libdir=/usr/lib/x86_64-linux-gnu

echo ">> ninja"
LC_ALL=C.UTF-8 ninja -C _b

echo ">> meson install（剥离 build rpath）"
LC_ALL=C.UTF-8 meson install -C _b --destdir "$WORK/inst"

mkdir -p "$OUT"
cp "$WORK/inst/usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0" "$OUT/libfprint-2.so.2.0.0"

echo
echo "完成：$OUT/libfprint-2.so.2.0.0"
md5sum "$OUT/libfprint-2.so.2.0.0"
echo "参考稳定版 md5：f3e225f99b8fbec442a4aac8c704ddbb"
if readelf -d "$OUT/libfprint-2.so.2.0.0" 2>/dev/null | grep -qE "RPATH|RUNPATH"; then
  echo "警告：产物带 rpath（与稳定版不一致，可能安装方式不同）"
else
  echo "rpath：无（与稳定版一致）"
fi
