/* hit_after_destroy_test.c — 复现"点终端却点到桌面"的回归测试。
 *
 * 场景：GTK/VTE 终端每帧 destroy 旧 buffer + create 新 buffer。旧实现在 buffer
 * 销毁时把 surface 的 pixels/buf_w 清零，于是窗口虽然画出来了，但命中测试
 * (hit_test 依赖 mapped && buf_w>0) 永远跳过它 → 点击落到桌面、焦点切不过去。
 *
 * 本测试：
 *  1) 客户端 commit 一个红色窗口；
 *  2) 父进程合成确认窗口出现；
 *  3) 客户端销毁 wl_buffer（但不销毁 surface），模拟 GTK 换 buffer 的空窗期；
 *  4) 断言：surface 仍 mapped、ld_wl_has_windows() 为真、ld_wl_pointer() 命中窗口。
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
/* 用位置初始化兼容不同 libwayland 版本的 listener 字段布局 */
static const struct wl_pointer_listener ptr_l = {
    noop_p4, noop_p, noop_p_axis, noop_p4, noop_p_axis,
};

/* 共享状态：客户端写，父进程读 */
struct shared {
    int committed;      /* 已 commit 窗口 */
    int buffer_destroyed; /* 已销毁 buffer（surface 仍在） */
    int alive;          /* 客户端仍存活 */
};

static int run_client(const char *sock, struct shared *sh)
{
    struct wl_display *d = wl_display_connect(sock);
    if (!d) return 1;
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(d);
    if (!g_comp || !g_shm || !g_seat) return 2;
    /* 必须 get_pointer：否则 compositor 侧该客户端没有 pointer resource，
     * ld_wl_pointer 拿不到发送目标会返回 false，与窗口命中无关。 */
    struct wl_pointer *ptr = wl_seat_get_pointer(g_seat);
    wl_pointer_add_listener(ptr, &ptr_l, NULL);

    size_t sz = SIDE * SIDE * 4;
    int fd = memfd_create("ldhit", 0);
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
    struct wl_surface *s = wl_compositor_create_surface(g_comp);
    wl_surface_attach(s, buf, 0, 0);
    wl_surface_damage(s, 0, 0, SIDE, SIDE);
    wl_surface_commit(s);
    wl_display_roundtrip(d);
    sh->committed = 1;

    /* 等父进程合成几帧后销毁 buffer，但故意不销毁 surface：模拟 GTK 换 buffer 空窗 */
    usleep(400000);
    wl_buffer_destroy(buf);   /* 关键：buffer 没了，窗口必须还能显示 + 可点击 */
    wl_display_roundtrip(d);
    sh->buffer_destroyed = 1;
    sh->alive = 1;

    usleep(1200000);          /* 给父进程充分时间做命中测试 */

    sh->alive = 0;
    wl_surface_destroy(s);
    wl_shm_pool_destroy(pool);
    wl_display_disconnect(d);
    munmap(p, sz);
    close(fd);
    return 0;
}

int main(void)
{
    char dir[] = "/tmp/ldhittestXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-hit-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }

    unsigned char *fbmem = calloc(FB_W*FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W*4 };

    struct shared *sh = mmap(NULL, sizeof(*sh), PROT_READ|PROT_WRITE,
                             MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid == 0) { int rc = run_client("ld-hit-0", sh); _exit(rc); }

    int hit_ok_after_destroy = 1;
    int ever_mapped = 0;
    int tested_after_destroy = 0;
    time_t t0 = time(NULL);
    while (time(NULL) - t0 < 5) {
        ld_wl_dispatch(wl, 5);
        memset(fbmem, 0, FB_W*FB_H*4);
        ld_wl_composite(wl, &fb);
        ld_wl_send_frames(wl);

        if (sh->committed && ld_wl_has_windows(wl)) ever_mapped = 1;

        /* 在"buffer 已销毁、surface 仍在"的空窗期做命中测试 */
        if (sh->buffer_destroyed && sh->alive) {
            tested_after_destroy = 1;
            int cx = WIN_X + SIDE/2, cy = WIN_Y + SIDE/2;
            if (!ld_wl_has_windows(wl)) hit_ok_after_destroy = 0;
            if (!ld_wl_pointer(wl, -1, cx, cy)) hit_ok_after_destroy = 0; /* 移动应命中窗口 */
        }
        usleep(5000);
    }

    int child_rc = 0;
    waitpid(pid, &child_rc, 0);

    printf("child_rc=%d ever_mapped=%s tested_after_destroy=%s hit_ok_after_destroy=%s\n",
           child_rc, ever_mapped?"YES":"NO", tested_after_destroy?"YES":"NO",
           hit_ok_after_destroy?"YES":"NO");
    int pass = (child_rc == 0) && ever_mapped && tested_after_destroy && hit_ok_after_destroy;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");

    ld_wl_destroy(wl);
    free(fbmem);
    munmap(sh, sizeof(*sh));
    return pass ? 0 : 1;
}
