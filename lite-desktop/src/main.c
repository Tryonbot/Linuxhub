/* lite-desktop — 自研极简移动桌面 + 内嵌 Wayland compositor，运行在 LinuxHub 容器内。
 *
 * 呈现链（Anland / WD）：
 *   本程序 guest → /run/husk/display.sock → 宿主 libhusk_wd.so → Android 上屏
 *
 * Wayland：
 *   本程序同时是一个最小 Wayland compositor，监听 wayland socket（默认 wayland-0）。
 *   原生客户端 (GTK/Qt/SDL/) 设 WAYLAND_DISPLAY 后连接，开窗并提交 shm buffer，
 *   由本程序软件合成到 WD dmabuf。
 *
 * 设计原则：不依赖 GNOME/Mutter/KWin/wlroots；纯 CPU 渲染，占用极小。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>

#include "ld_gfx.h"
#include "ld_shell.h"
#include "ld_apps.h"
#include "ld_wayland.h"
#include "display_producer.h"
#include "protocol.h"

static volatile int g_running = 1;
static void on_sigint(int s) { (void)s; g_running = 0; }

/* 软键盘文本载荷缓冲（INPUT_TYPE_TEXT_INPUT 的变长 UTF-8 字节） */
#define TEXT_BUF_MAX 4096
static unsigned char g_text_buf[TEXT_BUF_MAX];

/* dock 应用启动回调：由 ld_shell 在 dock 点击时调用 */
static ld_apps_t g_apps;
static void on_app_launch(int index, void *userdata)
{
    (void)userdata;
    /* 长按/连续点击时 WD 链可能发来多个 DOWN，若每次都 fork 就会堆叠出一堆
     * 终端窗口，视觉上表现为"反复打开关闭"。已在运行的 app 直接忽略重复启动。 */
    if (ld_apps_is_running(index)) return;
    ld_apps_launch(&g_apps, index);
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    /* argv[1] 保持兼容：WD 呈现链 socket 路径（会话脚本传入 HUSK_WD_SOCKET）。
     * Wayland socket 名走环境变量 LITE_WAYLAND_SOCKET，默认 wayland-0。 */
    const char *wd_socket = (argc >= 2 && argv[1][0]) ? argv[1] : "/run/husk/display.sock";
    const char *wl_socket = getenv("LITE_WAYLAND_SOCKET");
    if (!wl_socket || !wl_socket[0]) wl_socket = "wayland-0";

    /* ---- 连接 WD 呈现链 daemon ---- */
    display_ctx *ctx = NULL;
    if (connect_to_deamon(&ctx, wd_socket) < 0 || !ctx) {
        fprintf(stderr, "[lite-desktop] cannot connect to WD daemon at %s\n", wd_socket);
        return 1;
    }

    uint32_t w = 0, h = 0, fmt = 0, refresh = 0;
    if (get_screen_info(ctx, &w, &h, &fmt, &refresh) < 0 || !w || !h) {
        fprintf(stderr, "[lite-desktop] invalid screen info\n");
        disconnect(ctx);
        return 1;
    }
    fprintf(stderr, "[lite-desktop] screen %ux%u\n", w, h);

    /* ---- 启动内嵌 Wayland compositor ---- */
    ld_wl_t *wl = ld_wl_create((int)w, (int)h, wl_socket);
    if (!wl) {
        fprintf(stderr, "[lite-desktop] failed to create Wayland compositor\n");
        disconnect(ctx);
        return 1;
    }
    setenv("WAYLAND_DISPLAY", ld_wl_socket_name(wl), 1);
    if (!getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", "/run/user/0", 1);
    fprintf(stderr, "[lite-desktop] Wayland on %s\n", ld_wl_socket_name(wl));

    /* ---- 初始化 shell 背景（状态栏 / dock / 卡片）---- */
    ld_shell_t shell;
    ld_shell_init(&shell, (int)w, (int)h);

    /* ---- dock 应用启动器：加载应用列表并接到 shell ---- */
    int app_count = ld_apps_load(&g_apps);
    ld_shell_set_apps(&shell, &g_apps, on_app_launch, NULL);
    fprintf(stderr, "[lite-desktop] %d dock app(s) loaded\n", app_count);

    int fps = 0, frames = 0;
    time_t fps_tick = time(NULL);

    /* 最近一次指针绝对坐标（POINTER_BUTTON 事件不带坐标，需复用） */
    float ptr_x = 0.0f, ptr_y = 0.0f;

    /* connect_to_deamon() 完成后 ctx 仍处于 fallback：屏幕尺寸已在握，但 consumer
     * fd / dmabuf 尚未取得。上游 mutter 后端会驱动一个重连循环反复调用
     * try_exit_fallback()，拿到 consumer 后 poll_buffer_ready() 才会返回 1。
     * 缺了这一步的话 poll_buffer_ready() 第一行 `if (ctx->fallback) return 0`
     * 会让主循环永远 continue —— 进程活着、不报错、但一帧不画（全黑）。 */
    int fb_retry_logged = 0;
    while (g_running) {
        /* 每帧非阻塞派发 Wayland 客户端请求 */
        ld_wl_dispatch(wl, 0);

        /* fallback 中：反复尝试接管 consumer（成功即退出 fallback）。
         * 注意用非阻塞方式，失败时短暂 sleep 避免忙等。 */
        if (is_fallback(ctx)) {
            int rc = try_exit_fallback(ctx);
            if (rc == 0) {
                fprintf(stderr, "[lite-desktop] consumer attached, left fallback\n");
            } else {
                if (!fb_retry_logged) {
                    fprintf(stderr, "[lite-desktop] waiting for WD consumer (fallback)\n");
                    fb_retry_logged = 1;
                }
                usleep(20000); // 20ms
                continue;
            }
        }

        /* 等待 WD consumer 发布可写 buffer（短超时，保证客户端事件及时处理） */
        int ready = poll_buffer_ready(ctx, 16);
        if (ready != 1) continue;

        /* ---- 排空输入事件 ----
         * LinuxHub 的 WD 链把手指滑动转成"鼠标指针"事件发给容器：
         *   POINTER_MOTION 携带绝对 x/y，POINTER_BUTTON 只有按键码不含坐标。
         * 因此维护一个最近指针坐标 ptr_x/ptr_y，供 button 事件复用。
         * 事件优先转发给命中的 Wayland 窗口，未被消费才驱动 shell
         * （卡片拖动 / dock 点击）。 */
        struct InputEvent ev;
        int r;
        while ((r = poll_input_event(ctx, &ev, 0)) == 1) {
            if (ev.type == INPUT_TYPE_POINTER_MOTION) {
                ptr_x = ev.pointer_motion.x;
                ptr_y = ev.pointer_motion.y;
                int consumed = ld_wl_pointer(wl, -1, ptr_x, ptr_y); /* -1 = 移动 */
                if (!consumed)
                    ld_shell_touch(&shell, 2 /* MOVE */, ptr_x, ptr_y, (int)w, (int)h);
            } else if (ev.type == INPUT_TYPE_POINTER_BUTTON) {
                /* Android 发 Linux input code：BTN_LEFT=0x110 */
                if (ev.pointer_button.button == 0x110) {
                    int act = ev.pointer_button.pressed ? 0 /* DOWN */ : 1 /* UP */;
                    int consumed = ld_wl_pointer(wl, act, ptr_x, ptr_y);
                    if (!consumed)
                        ld_shell_touch(&shell, act, ptr_x, ptr_y, (int)w, (int)h);
                } else {
                    /* 右键/中键等只转发给窗口，不驱动 shell */
                    int act = ev.pointer_button.pressed ? 0 : 1;
                    ld_wl_pointer(wl, act, ptr_x, ptr_y);
                }
            } else if (ev.type == INPUT_TYPE_TOUCH) {
                /* 兼容原生 touch 事件（有些客户端会直接发） */
                int consumed = ld_wl_touch(wl, ev.touch.action, ev.touch.x, ev.touch.y);
                if (!consumed)
                    ld_shell_touch(&shell, ev.touch.action, ev.touch.x, ev.touch.y, (int)w, (int)h);
            } else if (ev.type == INPUT_TYPE_KEY) {
                /* Android 发来的 keycode 已是 evdev 码，转发给聚焦窗口（终端）。
                 * action: 0=DOWN 1=UP（与 WdBridge.Input 一致）。 */
                ld_wl_key(wl, ev.key.action, ev.key.keycode);
            } else if (ev.type == INPUT_TYPE_TEXT_INPUT) {
                /* 软键盘（Gboard/系统输入法）打出的字符走这条变长文本通道，
                 * 头里的 size 后面跟原始 UTF-8 字节。必须立刻读走载荷，否则
                 * 协议会话会卡在"载荷未读"状态。转成按键发给聚焦窗口。 */
                uint32_t sz = ev.text_input.size;
                if (sz > 0 && sz <= TEXT_BUF_MAX) {
                    int got = poll_input_event_extend_data(ctx, g_text_buf, sz, 0);
                    if (got == 1)
                        ld_wl_text(wl, (const char *)g_text_buf, sz);
                }
            }
            /* AXIS(滚动)/REFRESH 留作后续扩展 */
        }
        /* 回收已退出的应用子进程，避免僵尸 */
        ld_apps_reap();

        /* ---- 取可写 dmabuf 并 mmap ---- */
        int idx = get_selected_idx(ctx);
        int fd = get_dmabuf_fd_at(ctx, idx);
        struct buf_info info;
        if (fd < 0 || get_dmabuf_info_at(ctx, idx, &info) < 0) continue;

        size_t size = (size_t) info.stride * info.height;
        void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, info.offset);
        if (p == MAP_FAILED) continue;

        ld_fb_t fb = {
            .pixels = (uint8_t *) p,
            .width  = info.width,
            .height = info.height,
            .stride = info.stride,
        };

        frames++;
        time_t now = time(NULL);
        if (now - fps_tick >= 1) { fps = frames; frames = 0; fps_tick = now; }

        /* 1) shell 背景 */
        ld_shell_draw(&shell, &fb, fps, frames);
        /* 2) Wayland 客户端窗口叠在背景上 */
        ld_wl_composite(wl, &fb);

        /* 3) 真机诊断叠层：把命中链路画在屏幕下方，便于定位点击落到桌面的问题 */
        {
            ld_color_t dbg = {0xff, 0xe0, 0x40, 0xff};
            ld_draw_text(&fb, 24, (int)fb.height - 128, ld_wl_diag_line(0), dbg, 1);
            ld_draw_text(&fb, 24, (int)fb.height - 110, ld_wl_diag_line(1), dbg, 1);
            /* 提交层诊断：写入 slot / 发送时刻 slot / 槽位错配累计。
             * 副键盘弹出时若 MM 快速增长而画面闪，即为槽位错配未根治。 */
            {
                char sline[96];
                int live = get_selected_idx_raw(ctx);
                snprintf(sline, sizeof(sline),
                         "SLOT w=%d live=%d MM=%lu FB=%d",
                         idx, live, ld_producer_slot_mismatch_count(),
                         is_fallback(ctx) ? 1 : 0);
                ld_color_t cslot = {0xff, 0x60, 0xf0, 0xff};
                ld_draw_text(&fb, 24, (int)fb.height - 92, sline, cslot, 1);
            }
        }

        munmap(p, size);

        /* 3) 通知客户端渲染下一帧 */
        ld_wl_send_frames(wl);

        /* ---- 提交帧 ---- */
        set_render_fence(ctx, -1);
        /* 报告本帧实际写入的 slot，而不是发送时刻重读的 shared index。
         * 副键盘弹出会挪动宿主的合成节奏，使两者错开一帧 → 宿主展示旧 buffer → 终端闪。 */
        trigger_refresh_idx(ctx, idx);
    }

    fprintf(stderr, "[lite-desktop] exiting\n");
    ld_wl_destroy(wl);
    disconnect(ctx);
    return 0;
}
