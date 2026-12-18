#!/usr/bin/env bash
# 交叉编译 lite-desktop 为 ARM64（LinuxHub 容器 rootfs 用）。
#
# 目标环境是 Ubuntu rootfs（glibc），产物必须是 glibc ELF：
#   interpreter=/lib/ld-linux-aarch64.so.1，依赖 libc.so.6 / libffi.so.8 / libwayland-server.so.0
# 注意：不能用 Android NDK clang —— 它产出 Bionic (/system/bin/linker64)，容器里跑不起来。
#
# Wayland：内嵌 compositor 依赖 libwayland-server.so.0。为了保证 ABI 与目标 rootfs
# 完全一致，本脚本链接 vendor/wayland/lib 下从官方镜像提取的同版本 (1.22.0) aarch64 库。
# 运行时由 rootfs 自带的同名库提供（见 README 的部署章节）。
#
# 产物：bin/lite-desktop（ARM64 glibc ELF）。
set -euo pipefail
cd "$(dirname "$0")/.."

SRC=(src/main.c src/ld_gfx.c src/ld_shell.c src/ld_apps.c src/ld_wayland.c
     protocol/wayland-protocol.c protocol/xdg-shell-protocol.c
     vendor/producer/display_producer.c vendor/common/socket_utils.c)
INC="-Iinclude -Ivendor/producer -Ivendor/common -Iprotocol"
WL_LIB_DIR="vendor/wayland/lib"
# -rpath-link 让链接器能解析 libwayland-server 对 libffi.so.8 的传递依赖；
# rpath 指向容器内标准库位置；若部署到其他目录可用 LD_LIBRARY_PATH 覆盖。
LDFLAGS="-L$WL_LIB_DIR -Wl,-rpath-link,$WL_LIB_DIR -Wl,-rpath,/usr/lib/aarch64-linux-gnu -Wl,-rpath,/opt/lite-desktop/lib"
LDLIBS="-lwayland-server -pthread -lm"
OUT=bin/lite-desktop
mkdir -p bin

echo "== lite-desktop aarch64 build (with Wayland compositor) =="

if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    echo "[1/2] using aarch64-linux-gnu-gcc (glibc, target rootfs)"
    aarch64-linux-gnu-gcc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC \
        "${SRC[@]}" -o "$OUT" $LDFLAGS $LDLIBS

elif [ "$(uname -m)" = "aarch64" ] && [ -e /lib/ld-linux-aarch64.so.1 ]; then
    echo "[2/2] native aarch64 glibc build"
    cc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC \
        "${SRC[@]}" -o "$OUT" $LDFLAGS $LDLIBS

else
    echo "ERROR: 需要 glibc ARM64 工具链。请安装 gcc-aarch64-linux-gnu。" >&2
    exit 1
fi

echo "built: $OUT"
file "$OUT" || true
ls -lh "$OUT"

# ---- 校验产物是 glibc aarch64 ELF（防止误用 NDK/Bionic）----
echo "== verify =="
if command -v aarch64-linux-gnu-readelf >/dev/null 2>&1; then
    aarch64-linux-gnu-readelf -l "$OUT" | grep -q '/lib/ld-linux-aarch64.so.1' \
        && echo "OK: interpreter = /lib/ld-linux-aarch64.so.1" \
        || { echo "ERROR: wrong interpreter (expected glibc)" >&2; exit 1; }
    echo "-- NEEDED --"
    aarch64-linux-gnu-readelf -d "$OUT" | grep NEEDED
fi
