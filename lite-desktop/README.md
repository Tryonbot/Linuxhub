# lite-desktop — 自研极简移动桌面（LinuxHub 分支）

一个**完全自研、不依赖任何第三方桌面环境**的轻量 compositor，专为 LinuxHub 的
Anland/WD 呈现链和移动设备设计。这是对"放弃 GNOME/KDE、自己写一个桌面"方案的落地骨架。

## 为什么这个方案能绕开之前所有死结

前面尝试 KDE 时撞了四道墙：KDE 镜像拿不到、KWin 后端没产物、应用层写死 GNOME、
glibc ABI 不兼容。`lite-desktop` 换了一条根本不同的路：

| 死结 | lite-desktop 怎么绕开 |
|---|---|
| 没有 KDE rootfs 镜像 | **复用官方现成的 GNOME 镜像**（1.54GB），只删掉 gnome-shell/mutter，加一个 74KB 的小程序 |
| KWin 后端拿不到 | 不依赖任何 compositor；自己对接 WD 链，官方把这条链做成了合成器无关的 C ABI |
| 应用层写死 GNOME | 只改一处会话启动命令（`exec gnome-shell` → `exec lite-desktop`） |
| glibc ABI 不兼容 | 往**现有** 24.04 镜像里加程序，不换底座；产物只依赖 `libc.so.6`，已在实测中确认兼容 |

## 核心事实（都来自实测，不是推测）

1. **WD 呈现链是通用 C ABI**。`libdisplay_producer` 暴露的是纯 C API：
   ```c
   connect_to_deamon(ctx, "/run/husk/display.sock")  // 连宿主 daemon
   get_screen_info(...)                               // 拿屏幕尺寸
   get_dmabuf_fd_at(ctx, idx) + mmap()                // 拿缓冲、直接写像素
   set_render_fence(ctx, -1) + trigger_refresh(ctx)   // 上屏
   poll_input_event(ctx, &ev, 0)                      // 收触摸/按键
   ```
   官方头文件 `anland_scene.h` 原文写明它"故意不含 Qt/GObject/Rust/Android 类型，
   让每个 DE 翻译成同一套契约"——即为自研 compositor 预留。

2. **不需要 GPU/EGL/GBM/wlroots**。官方冒烟桩 `wd-producer-stub.c` 证明：线性 ABGR8888 的
   dma-buf 可以直接 `mmap` 用 CPU 写像素。本骨架沿用这条最简路径——没有独立合成器进程、
   没有 GPU 栈、没有 X11、没有 D-Bus session。但**内嵌了一个最小 Wayland compositor**
   （见 `WAYLAND.md`）：复用镜像自带的 `libwayland-server`，让原生 GTK/Qt/SDL 客户端能开窗出画，
   而不需要引入 wlroots 这类重型依赖。

3. **产物极小、依赖极少**。交叉编译出的 ARM64 二进制约 **82KB**，动态依赖
   `libwayland-server.so.0`、`libc.so.6`、`ld-linux-aarch64.so.1`，全部在官方镜像中已确认存在
   （`libwayland-server` 再依赖 `libffi.so.8`，同样随镜像自带）。

## 已完成的验证

- ✅ 本地 x86 编译：无警告、无错误
- ✅ 离屏渲染测试：状态栏 / 窗口卡片 / 文字 / dock 全部正确出图（`tests/*.png`）
- ✅ 触摸交互测试：点击标题栏 + 拖动，断言窗口坐标确实改变（`moved=YES`）
- ✅ **Wayland 端到端测试**：真实客户端连 socket → 建 surface → 提交红色 shm buffer →
     compositor 合成后 framebuffer 检测出红块（`RESULT: PASS`，`tests/wayland_test.c`）
- ✅ ARM64 交叉编译：产出 `bin/lite-desktop`（ELF aarch64，约 82KB，含 Wayland compositor）
- ✅ 依赖兼容性：二进制所需动态库在官方 rootfs 镜像中逐一确认存在
- ✅ 无 daemon 时的行为：优雅报错退出，不崩溃

## 目录结构

```
lite-desktop/
├── src/
│   ├── main.c          # 事件循环：连 daemon → 派发 Wayland → 合成 → 上屏 → 输入
│   ├── ld_gfx.c        # 纯软件光栅化（矩形/圆角/5x7 点阵字体/alpha 混合）
│   ├── ld_shell.c      # 极简 shell：窗口栈、焦点、拖动、dock
│   └── ld_wayland.c    # 内嵌 Wayland compositor（surface/shm/seat/xdg-shell）
├── include/            # 头文件（含 ld_wayland.h）
├── protocol/           # wayland-scanner 生成的协议胶水（wayland + xdg-shell）
├── vendor/
│   ├── producer/       # 从 HuskWD 引入的 WD 呈现链（display_producer.c）
│   ├── common/         # socket_utils.c + protocol.h
│   └── wayland/lib/    # 从官方镜像提取的 aarch64 libwayland-server/libffi（交叉链接用）
├── session/
│   └── lite-session.sh # 容器内会话脚本模板（替代 gnome-shell 会话）
├── scripts/
│   └── build-aarch64.sh# ARM64 交叉编译脚本（含 Wayland 链接与 ELF 校验）
├── tests/
│   ├── render_test.c   # 离屏渲染 + 触摸交互测试
│   ├── wayland_test.c  # Wayland 端到端测试（真实客户端 → 合成 → 像素断言）
│   └── frame_*.png     # 渲染效果预览
├── WAYLAND.md          # Wayland compositor 设计、协议支持与部署说明
└── Makefile            # 本地编译（验证用）
```

## 真机验证步骤（关键，我这边没有设备）

**这个骨架能在沙箱编译和离屏验证，但"第一帧能不能亮屏、触摸通不通"必须在工程机上验证。**
前面已确认呈现链接口正确，剩下的主要是真机联调。

1. **准备 rootfs**：以官方 myth-hades 镜像为基础，删除/禁用 `gnome-shell`、`mutter`
   的会话自启（不要删 pipewire 和 GPU 驱动，后续可能要用）。
2. **放入二进制**：
   ```sh
   adb push bin/lite-desktop /data/local/tmp/
   # 在容器内：
   mkdir -p /opt/lite-desktop/bin
   cp /data/local/tmp/lite-desktop /opt/lite-desktop/bin/
   chmod +x /opt/lite-desktop/bin/lite-desktop
   ```
3. **配会话**：按 `SESSION_PATCH.md` 改会话生成逻辑，把 `exec gnome-shell` 换成
   `exec /opt/lite-desktop/bin/lite-desktop "$HUSK_WD_SOCKET"`。
4. **启动观察**：重启容器 / App，看是否有画面。若黑屏，用 `logcat` 抓 `lite-desktop`
   的 stderr，常见原因是 socket 路径不对或 consumer 还没就绪（骨架会自动等待重连）。
5. **验证触摸**：拖窗口标题栏、点 dock 切可见性，确认 `poll_input_event` 收到的坐标正确。

## 当前能力与边界（诚实说明）

**已实现**：软件合成、窗口拖动、dock、触摸输入、断线重连等待、FPS 显示。

**尚未实现**（骨架阶段有意留白）：
- 真实应用协议：目前窗口内容是示例卡片，不是真正的 app 窗口。下一步可接 Wayland
  (`wlroots` 作 library) 或更轻的自定义 app 协议，让真实应用把内容画到 layer 上。
- 状态栏真实数据（CPU/内存/电量目前是占位文本）。
- 视频/动画/输入法、多指手势细节。

**必须正视**：这是"最小出画原型"，目标是先把 显示链 + 输入链 跑通并验证出画，
而不是一个功能完整的桌面。第一帧出画需要真机确认——我无法在沙箱里替你完成这一步。

## 与 kde 分支的关系

本分支从 `main` 建立，**不含** `kde` 分支上那些误导性的字符串改动。
`kde` 分支的改动是失败的尝试（只改了 `rootfs-gnome`→`rootfs-kde` 字符串，导致
`FileNotFoundException`），建议不要使用。
