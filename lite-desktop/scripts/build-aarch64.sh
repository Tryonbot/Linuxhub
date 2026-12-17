#!/usr/bin/env bash
# 交叉编译 lite-desktop 为 ARM64（Android 工程机 rootfs 用）。
#
# 三种工具链任选其一（按优先级自动探测）：
#   1) Android NDK 的 clang + sysroot（推荐，与 App 的 NDK 一致）
#   2) aarch64-linux-gnu 交叉编译器（系统包 gcc-aarch64-linux-gnu）
#   3) 容器内本地编译（若已在 ARM64 环境）
#
# 产物：bin/lite-desktop（ARM64 ELF），拷贝进 rootfs 的
#       /opt/lite-desktop/bin/ 即可。
set -euo pipefail
cd "$(dirname "$0")/.."

SRC=(src/main.c src/ld_gfx.c src/ld_shell.c
     vendor/producer/display_producer.c vendor/common/socket_utils.c)
INC="-Iinclude -Ivendor/producer -Ivendor/common"
OUT=bin/lite-desktop
mkdir -p bin

echo "== lite-desktop aarch64 build =="

if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -x "$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang" ]; then
    CC="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android34-clang"
    echo "[1/3] using Android NDK clang: $CC"
    "$CC" -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC "${SRC[@]}" -o "$OUT" -pthread

elif command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    echo "[2/3] using aarch64-linux-gnu-gcc"
    aarch64-linux-gnu-gcc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC "${SRC[@]}" -o "$OUT" -pthread

elif [ "$(uname -m)" = "aarch64" ]; then
    echo "[3/3] native aarch64 build"
    cc -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE $INC "${SRC[@]}" -o "$OUT" -pthread

else
    echo "ERROR: 找不到 ARM64 工具链。请设置 ANDROID_NDK_HOME，或安装 gcc-aarch64-linux-gnu。" >&2
    echo "  apt install gcc-aarch64-linux-gnu" >&2
    exit 1
fi

echo "built: $OUT"
file "$OUT" || true
ls -lh "$OUT"
