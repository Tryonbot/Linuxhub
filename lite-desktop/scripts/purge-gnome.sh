#!/bin/bash
# 从解压后的 rootfs 中物理卸载 GNOME 桌面栈。
# 用法: purge-gnome.sh <rootfs-dir>
#
# 策略（安全第一）：
#   1. 仅删除下方白名单包（GNOME Shell / Mutter / GDM / GNOME 应用）拥有的文件。
#   2. 排除所有其它 dpkg 包也拥有的文件（共享文件绝不删，如 /usr/lib 下的公共库）。
#   3. 跳过目录条目与 dpkg 元数据目录本身，只删普通文件/符号链接。
#   4. 删除后清理变空的目录（rmdir 只删空目录，安全）。
# 目的：真机 rootfs 里彻底无 GNOME，且 GTK/GLib/lite-desktop 依赖的库完好。
set -euo pipefail

ROOT="${1:?用法: purge-gnome.sh <rootfs-dir>}"
ROOT="$(cd "$ROOT" && pwd)"
DPKG="$ROOT/var/lib/dpkg/info"

# 要卸载的包名（GNOME Shell 桌面环境 + 主要 GNOME 应用；不含被大量软件依赖的
# libgtk/libglib/libgdk-pixbuf 等，那些包名不含 gnome，天然保留）。
PACKAGES=(
  gnome-shell gnome-shell-common
  gnome-shell-extension-appindicator gnome-shell-extension-desktop-icons-ng
  gnome-shell-extension-ubuntu-dock gnome-shell-extension-ubuntu-tiling-assistant
  mutter mutter-common mutter-common-bin
  gnome-session gnome-session-bin gnome-session-common
  gnome-settings-daemon gnome-settings-daemon-common
  gnome-control-center gnome-control-center-data
  gdm3
  xdg-desktop-portal-gnome
  gnome-keyring pinentry-gnome3
  # lite-desktop 需要真实应用：终端 + 文本编辑器是 GTK/VTE 应用，
  # 原生支持 Wayland 后端，不属于"桌面环境外壳"，予以保留。
  # gnome-terminal gnome-terminal-data gnome-text-editor  <-- 不再 purge
  gnome-bluetooth-sendto network-manager-gnome
  gnome-backgrounds gnome-themes-extra gnome-themes-extra-data
  yaru-theme-gnome-shell
  gir1.2-mutter-14 gir1.2-gnomedesktop-3.0 gir1.2-gnomedesktop-4.0
)

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# 1) 生成"其它包拥有的文件"排除集。
# 遍历所有 .list，凡是不属于白名单包的行，记入 keep 集合。
: > "$WORK/keep"
for list in "$DPKG"/*.list; do
  [ -e "$list" ] || continue
  bn="$(basename "$list" .list)"
  is_target=0
  for p in "${PACKAGES[@]}"; do
    [ "$bn" = "$p" ] && { is_target=1; break; }
  done
  [ "$is_target" = 1 ] && continue
  # 非目标包：其拥有的每个路径加入 keep
  while IFS= read -r line; do
    [ -z "$line" ] && continue
    printf '%s\n' "$line" >> "$WORK/keep"
  done < "$list"
done
sort -u "$WORK/keep" -o "$WORK/keep"

# 2) 收集目标包要删的文件（跳过目录条目）。
: > "$WORK/remove"
for p in "${PACKAGES[@]}"; do
  list="$DPKG/$p.list"
  [ -e "$list" ] || continue
  while IFS= read -r line; do
    [ -z "$line" ] && continue
    [ "$line" = "/." ] && continue
    # 跳过明显是目录的条目（无扩展名且是已知共享父目录）
    case "$line" in
      /|/usr|/usr/bin|/usr/lib|/usr/libexec|/usr/share|/usr/include|/etc|/etc/*|/var|/var/lib|/var/lib/dpkg|/var/lib/dpkg/info) continue ;;
    esac
    printf '%s\n' "$line" >> "$WORK/remove"
  done < "$list"
done
sort -u "$WORK/remove" -o "$WORK/remove"

# 3) 从 remove 中剔除 keep（共享文件保护）。
comm -23 "$WORK/remove" "$WORK/keep" > "$WORK/final"

# 4) 执行删除：只删普通文件/符号链接，绝不删目录。
removed=0
while IFS= read -r rel; do
  [ -z "$rel" ] && continue
  target="$ROOT$rel"
  # 符号链接或普通文件才删；目录一律跳过
  if [ -L "$target" ] || { [ -f "$target" ] && [ ! -d "$target" ]; }; then
    rm -f "$target" && removed=$((removed+1))
  fi
done < "$WORK/final"

# 5) 删除目标包的 dpkg 元数据（保持包数据库一致）。
for p in "${PACKAGES[@]}"; do
  for ext in list md5sums postinst prerm postrm preinst conffiles; do
    rm -f "$DPKG/$p.$ext"
    rm -f "$DPKG/${p}:arm64.$ext"
  done
done

# 6) 不做全局 find -empty -delete —— 该操作在符号链接/union 文件系统上可能
#    误伤动态链接器等关键文件。留空目录无害，宁可保留也不冒险。

echo "GNOME 卸载完成：删除 $removed 个文件"
