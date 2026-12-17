#!/bin/sh
# lite-desktop 会话脚本模板（供容器内执行）。
#
# 这个脚本替代原 GNOME 会话：不再启动 gnome-shell，
# 而是 exec 我们自研的 lite-desktop compositor。
#
# 关键：HUSK_WD_SOCKET 必须由宿主注入（与 WdBridge.GUEST_SOCKET 一致），
# 它是 guest 端连到 Android 呈现 daemon 的 Unix socket 路径。
#
# 实际部署时，LinuxContainerManager 会把本模板渲染为
# /rootfs/.doro-lite-session 并以 husk 用户执行（见 SESSION_PATCH.md）。

set -e

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"
export HOME="${HOME:-/home/husk}"
export USER="${USER:-husk}"
export LOGNAME="${LOGNAME:-husk}"

# 呈现链 socket：宿主 WdBridge 在容器启动时通过环境变量注入。
# 默认值与官方 HuskWD 一致（/run/husk/display.sock）。
: "${HUSK_WD_SOCKET:=/run/husk/display.sock}"
export HUSK_WD_SOCKET

# lite-desktop 不需要 Wayland/X11、不需要 D-Bus session、不需要 GPU。
# 直接连 WD socket，纯 CPU 合成到 dma-buf。
unset WAYLAND_DISPLAY
export XDG_SESSION_TYPE=tty
export XDG_CURRENT_DESKTOP=LiteDesktop
export DESKTOP_SESSION=litedesktop

LITE_BIN=/opt/lite-desktop/bin/lite-desktop
if [ ! -x "$LITE_BIN" ]; then
    echo "lite-session: missing $LITE_BIN" >&2
    exit 127
fi

echo "lite-session: starting compositor on $HUSK_WD_SOCKET" >&2
exec "$LITE_BIN" "$HUSK_WD_SOCKET"
