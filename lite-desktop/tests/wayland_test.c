/* wayland_test.c - 端到端验证内嵌 compositor。
 *
 * 父进程：启动 compositor + 离屏 framebuffer，循环派发/合成。
 * 子进程：作为真实 Wayland 客户端连接 socket，创建 surface + shm buffer
 *         （填充纯红 ARGB8888）+ commit。
 * 断言：父进程合成后的 framebuffer 在窗口区域出现红色像素。
 *
 * 这验证了完整链路：socket → bind globals → surface → shm buffer →
 * commit → compositor 合成 → framebuffer 像素。
 */
#define _GNU_SOURCE
#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ld_wayland.h"

#define FB_W 800
#define FB_H 600
#define WIN_SIDE 100
#define WIN_X 30
#define WIN_Y 64

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;

static void reg_global(void *data, struct wl_registry *reg, uint32_t id,
                       const char *iface, uint32_t ver)
{
    (void)data;
    if (!strcmp(iface, "wl_compositor"))
        g_comp = wl_registry_bind(reg, id, &wl_compositor_interface, ver > 5 ? 5 : ver);
    else if (!strcmp(iface, "wl_shm"))
        g_shm = wl_registry_bind(reg, id, &wl_shm_interface, ver > 1 ? 1 : ver);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

/* 子进程：Wayland 客户端，画一个红色方块 */
static int run_client(const char *sock)
{
    struct wl_display *d = wl_display_connect(sock);
    if (!d) { fprintf(stderr, "[client] connect failed\n"); return 1; }

    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(d);
    if (!g_comp || !g_shm) {
        fprintf(stderr, "[client] missing wl_compositor/wl_shm\n");
        return 2;
    }

    size_t sz = WIN_SIDE * WIN_SIDE * 4;
    int fd = memfd_create("ldwl-shm", 0);
    if (fd < 0) return 3;
    if (ftruncate(fd, (off_t)sz) != 0) { close(fd); return 3; }
    unsigned char *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return 3; }

    /* ARGB8888 小端内存布局 = B,G,R,A；红色 = 00 00 FF FF */
    for (int i = 0; i < WIN_SIDE * WIN_SIDE; i++) {
        p[i*4+0] = 0x00; p[i*4+1] = 0x00;
        p[i*4+2] = 0xff; p[i*4+3] = 0xff;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, fd, (int32_t)sz);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, WIN_SIDE, WIN_SIDE,
                                    WIN_SIDE * 4, WL_SHM_FORMAT_ARGB8888);
    struct wl_surface *s = wl_compositor_create_surface(g_comp);
    wl_surface_attach(s, buf, 0, 0);
    wl_surface_commit(s);
    wl_display_roundtrip(d);
    fprintf(stderr, "[client] surface committed\n");

    usleep(1500000); /* 保持连接，父进程有足够时间合成 */

    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    wl_surface_destroy(s);
    wl_display_disconnect(d);
    munmap(p, sz);
    close(fd);
    return 0;
}

static int is_red(const unsigned char *px)
{
    return px[2] > 200 && px[0] < 60 && px[1] < 60 && px[3] == 0xff;
}

int main(void)
{
    char dir[] = "/tmp/ldwltestXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-test-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }
    fprintf(stderr, "[test] compositor socket=%s in %s\n", ld_wl_socket_name(wl), dir);

    unsigned char *fbmem = calloc(FB_W * FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W * 4 };

    pid_t pid = fork();
    if (pid == 0) {
        int rc = run_client("ld-test-0");
        _exit(rc);
    }

    int found = 0;
    time_t t0 = time(NULL);
    while (time(NULL) - t0 < 6) {
        ld_wl_dispatch(wl, 10);
        memset(fbmem, 0, FB_W * FB_H * 4);
        ld_wl_composite(wl, &fb);
        ld_wl_send_frames(wl);

        for (int y = WIN_Y; y < WIN_Y + WIN_SIDE && !found; y++) {
            for (int x = WIN_X; x < WIN_X + WIN_SIDE; x++) {
                if (is_red(fbmem + (size_t)y * FB_W * 4 + (size_t)x * 4)) {
                    found = 1;
                    break;
                }
            }
        }
        if (found) break;
        usleep(10000);
    }

    int child_rc = 0;
    waitpid(pid, &child_rc, 0);

    /* 输出 PPM 便于人工查看 */
    FILE *f = fopen("/workspace/lite-desktop-wayland-test.ppm", "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
        for (int y = 0; y < FB_H; y++) {
            for (int x = 0; x < FB_W; x++) {
                unsigned char *px = fbmem + (size_t)y * FB_W * 4 + (size_t)x * 4;
                /* PPM 是 RGB 顺序，fb 是 BGR */
                fputc(px[2], f); fputc(px[1], f); fputc(px[0], f);
            }
        }
        fclose(f);
    }

    printf("client_rc=%d red_pixel_found=%s\n", child_rc, found ? "YES" : "NO");
    printf("RESULT: %s\n", (found && child_rc == 0) ? "PASS" : "FAIL");

    ld_wl_destroy(wl);
    free(fbmem);
    return (found && child_rc == 0) ? 0 : 1;
}
