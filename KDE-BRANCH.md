# LinuxHub · KDE Plasma 分支（实验性）

> 这是从 `xishanp/Linuxhub` fork 出的实验分支，目标是把桌面从 GNOME 46 替换为 KDE Plasma，
> 并移除随包第三方应用。**请务必先读完本页再安装。**

## 已做的改动

- 桌面枚举与文案：`GNOME 46 原生桌面` → `KDE Plasma 桌面`（`ContainerModels.kt`）
- 系统镜像资产常量：`rootfs-gnome-arm64.bin` → `rootfs-kde-arm64.bin`，
  镜像标记前缀 `ubuntu-24.04-gnome-46-` → `ubuntu-24.04-kde-plasma-`（`LinuxContainerManager.kt`）
- 第三方应用清单清空：`vendor-app-tasks.tsv`、`gnome-packages.txt` 中的应用条目全部移除
  （LibreOffice / Thunderbird / VSCode / Claude Desktop / Chromium 等）
- 删除 Firefox 随包配置资产（`assets/firefox/`）

## ⚠️ 当前产物的真实状态（重要）

**本分支的 APK 由 GitHub Actions 从源码编译，但源码仓库不包含系统镜像与离线应用资产**
（上游用 `.gitignore` 排除了 `rootfs-*.bin`、`*.tar`、`vendor-apps-arm64.tar` 等大文件）。

因此云端编译出的 APK：

1. **不含 KDE（也不含 GNOME）系统盘** —— 首次启动初始化会因找不到
   `offline/rootfs-kde-arm64.bin` 而失败；
2. **呈现层不兼容** —— 上游 HuskWD 是给 GNOME/Mutter 写的 Wayland 直连后端
   （硬编码 `libmutter-14`），KDE 的 KWin 需要另一套后端，位于独立仓库
   `xishanp/HuskWD`，本分支未改动；
3. **签名为 CI 临时生成** —— 不能覆盖安装上游正式包，需先卸载。

换言之：**这是源码层面的 KDE 方向分支，产物用于验证编译链，不是可日常使用的桌面系统。**

## 要让它真正跑起 KDE，还需要

- 提供一份 ARM64 的 KDE Plasma rootfs 镜像，按 `tools/offline/` 的锁定格式打包，
  并同步 `LinuxContainerManager.kt` 里的 `SYSTEM_IMAGE_SIZE` / `SYSTEM_IMAGE_SHA256`；
- 在 `xishanp/HuskWD` 为 KWin 实现 Anland/WD 呈现后端；
- 把会话脚本从 `gnome-shell` 迁移到 `plasmashell` / `kwin_wayland`。

## 编译

推送到 `kde` 分支会触发 `.github/workflows/build-kde.yml`：
生成临时签名 → `assembleRelease` → 上传 APK 到 Actions 产物（Artifact）。
