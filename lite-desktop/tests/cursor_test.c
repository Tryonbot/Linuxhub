/* cursor_test.c — 回归测试："打开文件过一会出现的鼠标指针导致点不到"。
 *
 * 场景：GTK 把光标图片 attach 到一个 wl_surface 并 commit，然后调
 * wl_pointer.set_cursor(surf)。旧实现里 set_cursor 是 no-op，于是这个 24x24
 * 光标 surface 作为普通窗口混进 surfaces 链表：被 blit 到屏幕（用户看到凭空
 * 出现的鼠标指针），又参与命中测试抢占点击和键盘焦点 -> 控制不了。
 *
 * 本测试：
 *  1) 客户端 commit 一个正常窗口 surface；
 *  2) 客户端再 commit 一个 cursor surface，并对它 set_cursor；
 *  3) 父进程合成，断言 ld_wl_composite() 只 blit 1 个窗口（cursor 被跳过）；
 *  4) 断言命中窗口中心仍成功（cursor 不抢焦点）。
 */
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
#define SIDE 100
#define WIN_X 30
#define WIN_Y 64

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;
static struct wl_seat *g_seat;

static void reg_global(void *d, struct wl_registry *reg, uint32_t id,
                       const char *iface, uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, "wl_compositor"))
        g_comp = wl_registry_bind(reg, id, &wl_compositor_interface, ver > 5 ? 5 : ver);
    else if (!strcmp(iface, "wl_shm"))
        g_shm = wl_registry_bind(reg, id, &wl_shm_interface, ver > 1 ? 1 : ver);
    else if (!strcmp(iface, "wl_seat"))
        g_seat = wl_registry_bind(reg, id, &wl_seat_interface, ver > 5 ? 5 : ver);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d;(void)r;(void)id; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };
static void noop_p(void *d, struct wl_pointer *p) { (void)d;(void)p; }
static void noop_p4(void *d, struct wl_pointer *p, uint32_t a, uint32_t b)
{ (void)d;(void)p;(void)a;(void)b; }
static void noop_p_axis(void *d, struct wl_pointer *p, uint32_t a, wl_fixed_t b)
{ (void)d;(void)p;(void)a;(void)b; }
static const struct wl_pointer_listener ptr_l = {
    noop_p4, noop_p, noop_p_axis, noop_p4, noop_p_axis,
};

struct shared {
    int committed;
    int cursor_set;
    int alive;
};

static int run_client(const char *sock, struct shared *sh)
{
    struct wl_display *d = wl_display_connect(sock);
    if (!d) return 1;
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(d);
    if (!g_comp || !g_shm || !g_seat) return 2;
    struct wl_pointer *ptr = wl_seat_get_pointer(g_seat);
    wl_pointer_add_listener(ptr, &ptr_l, NULL);

    size_t sz = SIDE * SIDE * 4;
    int fd = memfd_create("ldcursor", 0);
    if (fd < 0) return 3;
    if (ftruncate(fd, (off_t)sz) != 0) { close(fd); return 3; }
    unsigned char *p = mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return 3; }
    for (int i = 0; i < SIDE*SIDE; i++) {
        p[i*4+0]=0; p[i*4+1]=0; p[i*4+2]=0xff; p[i*4+3]=0xff;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, fd, (int32_t)sz);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, SIDE, SIDE, SIDE*4,
                                                      WL_SHM_FORMAT_ARGB8888);

    /* 正常窗口 */
    struct wl_surface *win = wl_compositor_create_surface(g_comp);
    wl_surface_attach(win, buf, 0, 0);
    wl_surface_damage(win, 0, 0, SIDE, SIDE);
    wl_surface_commit(win);

    /* cursor surface：GTK 先把光标图片 commit 到独立 surface，再 set_cursor */
    struct wl_surface *cur = wl_compositor_create_surface(g_comp);
    wl_surface_attach(cur, buf, 0, 0);
    wl_surface_damage(cur, 0, 0, SIDE, SIDE);
    wl_surface_commit(cur);
    wl_display_roundtrip(d);

    sh->committed = 1;
    usleep(200000);

    /* 关键：把这个 surface 交给 compositor 当光标。修复后它应被标记 is_cursor，
     * 不再参与合成/命中。注意 set_cursor 需要 serial，这里用 0（测试不校验）。 */
    wl_pointer_set_cursor(ptr, 0, cur, 0, 0);
    wl_display_roundtrip(d);
    sh->cursor_set = 1;
    sh->alive = 1;

    usleep(1500000);
    sh->alive = 0;

    wl_surface_destroy(win);
    wl_surface_destroy(cur);
    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    wl_display_disconnect(d);
    munmap(p, sz);
    close(fd);
    return 0;
}

int main(void)
{
    char dir[] = "/tmp/ldcursortestXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-cursor-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }

    unsigned char *fbmem = calloc(FB_W*FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W*4 };

    struct shared *sh = mmap(NULL, sizeof(*sh), PROT_READ|PROT_WRITE,
                             MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid == 0) { int rc = run_client("ld-cursor-0", sh); _exit(rc); }

    int composite_ok = 1;   /* set_cursor 后合成数应为 1（只窗口，不含 cursor） */
    int hit_ok = 1;
    int tested = 0;
    time_t t0 = time(NULL);
    while (time(NULL) - t0 < 4) {
        ld_wl_dispatch(wl, 5);
        memset(fbmem, 0, FB_W*FB_H*4);
        int n = ld_wl_composite(wl, &fb);
        ld_wl_send_frames(wl);

        if (sh->cursor_set && sh->alive) {
            tested = 1;
            /* 核心断言：cursor surface 被标记后不再参与合成，只 blit 1 个窗口 */
            if (n != 1) composite_ok = 0;
            /* 命中窗口中心仍成功 */
            int cx = WIN_X + SIDE/2, cy = WIN_Y + SIDE/2;
            if (!ld_wl_pointer(wl, -1, cx, cy)) hit_ok = 0;
        }
        usleep(5000);
    }

    int child_rc = 0;
    waitpid(pid, &child_rc, 0);

    printf("child_rc=%d tested=%s composite_ok=%s hit_ok=%s\n",
           child_rc, tested?"YES":"NO", composite_ok?"YES":"NO", hit_ok?"YES":"NO");
    int pass = (child_rc == 0) && tested && composite_ok && hit_ok;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");

    ld_wl_destroy(wl);
    free(fbmem);
    munmap(sh, sizeof(*sh));
    return pass ? 0 : 1;
}
