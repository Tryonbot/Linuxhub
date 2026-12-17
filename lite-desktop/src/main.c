/* lite-desktop — 自研极简移动桌面，运行在 LinuxHub 容器内。
 *
 * 呈现链（Anland / WD）：
 *   本程序 guest → /run/husk/display.sock → 宿主 libhusk_wd.so → Android 上屏
 *
 * 设计原则：
 *   - 不依赖任何第三方 compositor（无 GNOME/Mutter/KWin/wlroots）
 *   - 纯 CPU 软件渲染，mmap 线性 dma-buf，无需 /dev/dri、EGL、GBM
 *   - 触摸输入是 20 字节定长协议，直接驱动 shell
 *
 * 事件循环严格遵循官方 tools/probe/wd-producer-stub.c 的调用顺序。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <errno.h>

#include "display_producer.h"   /* vendor/producer */
#include "protocol.h"           /* vendor/common */
#include "ld_gfx.h"
#include "ld_shell.h"

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int s) { (void)s; g_stop = 1; }

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
    const char *sock = (argc > 1) ? argv[1] : "/run/husk/display.sock";
    int max_seconds = (argc > 2) ? atoi(argv[2]) : 0; /* 0 = 无限，>0 = 演示秒数 */

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    fprintf(stderr, "[lite-desktop] connecting to %s\n", sock);

    display_ctx *ctx = NULL;
    if (connect_to_deamon(&ctx, sock) < 0 || !ctx) {
        fprintf(stderr, "[lite-desktop] FATAL: connect_to_deamon failed\n");
        return 1;
    }

    uint32_t w = 0, h = 0, fmt = 0, refresh = 0;
    if (get_screen_info(ctx, &w, &h, &fmt, &refresh) < 0 || !w || !h) {
        fprintf(stderr, "[lite-desktop] FATAL: no screen info from consumer\n");
        disconnect(ctx);
        return 1;
    }
    fprintf(stderr, "[lite-desktop] screen %ux%u fmt=0x%x refresh=%u bufs=%d\n",
            w, h, fmt, refresh, get_buf_count(ctx));

    /* 初始化桌面 shell */
    ld_shell_t shell;
    ld_shell_init(&shell, (int)w, (int)h);

    /* 帧率统计 */
    int64_t t0 = now_ms();
    int frames = 0, fps = 0;
    int64_t fps_tick = t0;

    while (!g_stop) {
        if (max_seconds > 0 && (now_ms() - t0) / 1000 >= max_seconds)
            break;

        /* 等待消费者发布可渲染目标（带超时，便于处理输入与退出） */
        int ready = poll_buffer_ready(ctx, 100);
        if (ready == -1) {
            /* consumer 丢失：库已回退到 fallback，循环等待重连 */
            fprintf(stderr, "[lite-desktop] consumer lost, waiting for reconnect...\n");
            continue;
        }
        if (ready != 1)
            continue;

        /* ---- 处理输入事件（非阻塞，尽量排空）---- */
        struct InputEvent ev;
        int r;
        while ((r = poll_input_event(ctx, &ev, 0)) == 1) {
            if (ev.type == INPUT_TYPE_TOUCH) {
                ld_shell_touch(&shell, ev.touch.action, ev.touch.x, ev.touch.y,
                               (int)w, (int)h);
            }
            /* 其他事件（按键/指针/刷新率）后续扩展 */
        }

        /* ---- 拿到消费者选中、可写的 dmabuf ---- */
        int idx = get_selected_idx(ctx);
        int fd = get_dmabuf_fd_at(ctx, idx);
        struct buf_info info;
        if (fd < 0 || get_dmabuf_info_at(ctx, idx, &info) < 0)
            continue;

        size_t size = (size_t) info.stride * info.height;
        void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, info.offset);
        if (p == MAP_FAILED)
            continue;

        /* ---- 软件合成到 dmabuf ---- */
        ld_fb_t fb = {
            .pixels = (uint8_t *) p,
            .width  = info.width,
            .height = info.height,
            .stride = info.stride,
        };

        frames++;
        if (now_ms() - fps_tick >= 1000) {
            fps = frames;
            frames = 0;
            fps_tick = now_ms();
        }
        ld_shell_draw(&shell, &fb, fps, frames);

        munmap(p, size);

        /* ---- 提交帧：无 GPU fence，直接触发刷新 ---- */
        set_render_fence(ctx, -1);
        trigger_refresh(ctx);
    }

    fprintf(stderr, "[lite-desktop] exiting, disconnecting\n");
    disconnect(ctx);
    return 0;
}
