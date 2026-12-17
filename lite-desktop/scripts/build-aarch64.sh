#!/usr/bin/env bash
# 交叉编译 lite-desktop 为 ARM64（Android 工程机 rootfs 用）。
#
# 目标运行环境是 LinuxHub 容器内的 Ubuntu rootfs（glibc），
# 因此产物必须是 glibc ELF：interpreter=/lib/ld-linux-aarch64.so.1，依赖 libc.so.6。
# 注意：不能用 Android NDK clang 编译！NDK 产物用 /system/bin/linker64 + libc.so，
# 在这个 Ubuntu 容器里根本跑不起来。
#
# 工具链按优先级探测：
#   1) aarch64-linux-gnu-gcc（系统包 gcc-aarch64-linux-gnu，产出正确的 glibc ELF）
#   2) 容器内本地编译（若已在 ARM64 的 glibc 环境）
#
# 产物：bin/lite-desktop（ARM64 glibc ELF），拷贝进 rootfs 的
#       /opt/lite-desktop/bin/ 即可。
set -euo pipefail
cd "$(dirname "$0")/.."

SRC=(src/main.c src/ld_gfx.c src/ld_shell.c
     vendor/producer/display_producer.c vendor/common/socket_utils.c)
INC="-Iinclude -Ivendor/producer -Ivendor/common"
OUT=bin/lite-desktop
mkdir -p bin

echo "== lite-desktop aarch64 build =="

# 注意：目标是 glibc rootfs（Ubuntu 容器），必须用 glibc 交叉编译器。
# 不能用 Android NDK clang —— 它产出的是 /system/bin/linker64 + libc.so（Bionic），
# 在 Ubuntu rootfs 里没有 Android linker 和 libc.so，无法运行。
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    echo "[1/2] using aarch64-linux-gnu-gcc (glibc, target rootfs)"
    aarch64-linux-gnu-gcc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC "${SRC[@]}" -o "$OUT" -pthread

elif [ "$(uname -m)" = "aarch64" ] && [ -e /lib/ld-linux-aarch64.so.1 ]; then
    echo "[2/2] native aarch64 glibc build"
    cc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC "${SRC[@]}" -o "$OUT" -pthread

else
    echo "ERROR: 需要 glibc ARM64 工具链。请安装 gcc-aarch64-linux-gnu。" >&2
    echo "  apt install gcc-aarch64-linux-gnu" >&2
    exit 1
fi

echo "built: $OUT"
file "$OUT" || true
ls -lh "$OUT"
