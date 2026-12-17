# lite-desktop 的 Wayland compositor

这一版把 lite-desktop 从"只会画静态卡片的 demo"升级成**真正的最小 Wayland 合成器**。
原生 Wayland 客户端（GTK4 / Qt / SDL2 / 裸 C）只要连到它的 socket，就能开窗、
收到 `xdg_toplevel.configure`、提交共享内存 buffer、并出现在 WD dmabuf 上。

## 为什么能实现：底座本来就自带 Wayland

官方 myth-hades rootfs（Ubuntu 24.04 / glibc 2.39）里本来就装了完整的 Wayland
服务端栈，只是被 GNOME/Mutter 占用着：

| 组件 | 镜像内路径 | 用途 |
|---|---|---|
| `libwayland-server.so.0.22.0` | `/usr/lib/aarch64-linux-gnu/` | compositor 核心库 |
| `libffi.so.8` | 同上 | libwayland-server 的传递依赖 |
| `wayland-server-protocol.h` 等头 | `/usr/include/wayland/` | 开发头 |
| `xdg-shell.xml` | `/usr/share/wayland-protocols/stable/xdg-shell/` | 窗口协议 |

我们没有引入任何新运行时依赖——把这些库从 GNOME 手里接管过来给 lite-desktop 用即可。
`libwayland-server` 是稳定的 C ABI，随镜像自带，版本天然一致（见 `vendor/wayland/lib/`）。

## 实现的协议

| Global | 版本 | 说明 |
|---|---|---|
| `wl_compositor` | 5 | 创建 surface / region |
| `wl_shm` | 1 | 共享内存 buffer（ARGB8888 / XRGB8888） |
| `wl_seat` | 5 | pointer / keyboard / touch capability |
| `wl_output` | 2 | 上报屏幕尺寸与刷新率 |
| `xdg_wm_base` | 7 | xdg_surface / xdg_toplevel / positioner |

支持的关键交互：
- 客户端 `get_toplevel` 后立刻收到 `configure`（给出建议窗口尺寸）；
- 客户端 `ack_configure` + `attach` shm buffer + `commit` → surface 变为已映射；
- compositor 每帧把所有已映射 surface 软件 blit 到背景之上，并发送 `wl_callback.done`
  驱动客户端下一帧；
- 触摸事件命中窗口时转成 `wl_touch.down/motion/up`（无 touch 资源时回退到 `wl_pointer`）。

**未实现**（保持最小）：子窗口 popup 渲染、窗口移动/缩放/最大化、键盘按键负载、
DMABUF/SHM 之外的 buffer 类型、clipboard、Xwayland。这些不影响"跑一个 GTK/SDL 应用"的主目标。

## 像素格式为什么能直接 blit

Wayland `WL_SHM_FORMAT_ARGB8888` 在小端 ARM64 上的内存字节序是 `B,G,R,A`，
和 lite-desktop 软件光栅化 `ld_fb`（`put_px` 写 `p[0]=B,p[1]=G,p[2]=R,p[3]=A`）
**完全一致**，因此 blit 时无需通道交换，直接逐像素拷贝（带 alpha 混合）。
`XRGB8888` 则强制 alpha=0xff。

## 在真机上跑客户端

compositor 启动时会在 `XDG_RUNTIME_DIR`（容器里默认 `/run/user/0`）下创建
`wayland-0` socket，并给自己 `setenv("WAYLAND_DISPLAY", "wayland-0")`。
从容器内启动客户端：

```sh
export XDG_RUNTIME_DIR=/run/user/0
export WAYLAND_DISPLAY=wayland-0
# 任意 Wayland 客户端，例如：
weston-terminal
# 或 SDL2 程序：
SDL_VIDEODRIVER=wayland ./your_sdl_app
```

单独验证 compositor 是否在监听：

```sh
ls -l /run/user/0/wayland-0
```

## 端到端测试（沙箱/CI 已跑通）

`tests/wayland_test.c` 会 fork 一个真实 Wayland 客户端：连 socket → bind globals →
建 surface → 提交红色 shm buffer → commit；父进程合成后检查 framebuffer 是否出现红块。

```sh
# 本地 x86
cc -O2 -std=c11 -D_GNU_SOURCE -Iinclude -Iprotocol \
   tests/wayland_test.c src/ld_wayland.c src/ld_gfx.c \
   protocol/wayland-protocol.c protocol/xdg-shell-protocol.c \
   -o /tmp/wayland_test -lwayland-client -lwayland-server
/tmp/wayland_test   # 输出 RESULT: PASS
```

CI（`.github/workflows/build-lite-desktop.yml`）每次提交都会在云端重跑这个测试 +
触摸拖动断言 + ARM64 交叉编译 + ELF 校验，产物为 `lite-desktop-arm64` artifact。

## 部署到工程机的注意事项

1. 把二进制放进 rootfs：
   ```sh
   mkdir -p /opt/lite-desktop/bin
   cp lite-desktop /opt/lite-desktop/bin/
   ```
2. Wayland 运行库用镜像自带的，无需随程序拷贝。若把程序放到非标准目录且
   `ld.so` 找不到 `libwayland-server.so.0`，可设：
   ```sh
   export LD_LIBRARY_PATH=/usr/lib/aarch64-linux-gnu:$LD_LIBRARY_PATH
   ```
3. 会话脚本（见 `SESSION_PATCH.md`）里 `exec gnome-shell --wayland` 改为
   `exec /opt/lite-desktop/bin/lite-desktop`，并确保设置
   `XDG_RUNTIME_DIR` 与 `WAYLAND_DISPLAY=wayland-0`。
4. 产物校验（防止误用 Android NDK 的 Bionic 产物）：
   ```sh
   aarch64-linux-gnu-readelf -l lite-desktop | grep ld-linux-aarch64
   aarch64-linux-gnu-readelf -d lite-desktop | grep NEEDED
   # 期望 NEEDED: libwayland-server.so.0 / libc.so.6 / ld-linux-aarch64.so.1
   ```
