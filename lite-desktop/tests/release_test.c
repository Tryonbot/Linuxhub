/* release_test.c - 整屏闪烁回归测试。
 *
 * 根因：compositor 从不发 wl_buffer.release，GTK/Qt 认为 buffer 一直被占用，
 * 只能不断 destroy + create 新 buffer；每次 destroy 又把 surface 置 unmapped，
 * 窗口在 unmapped/mapped 之间高频切换 = 整屏闪烁。
 *
 * 本测试用真实 wayland-client 断言：
 *  1) 合成完成后客户端收到 wl_buffer.release（buffer_release 生效）；
 *  2) 客户端收到 release 后"复用同一块 buffer 重新 commit"，surface 仍保持
 *     mapped（ld_wl_has_windows() 为 true），不再被误 unmapped；
 *  3) 反复 commit/reuse 多轮，都有 release，且 surface 始终在。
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

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;

/* 客户端侧统计 */
struct cli_stat {
    int release_count;   /* 收到的 wl_buffer.release 次数 */
    int client_alive;    /* 客户端窗口仍存活（未主动销毁 surface） */
};

static void reg_global(void *d, struct wl_registry *reg, uint32_t id,
                       const char *iface, uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, "wl_compositor"))
        g_comp = wl_registry_bind(reg, id, &wl_compositor_interface, ver > 5 ? 5 : ver);
    else if (!strcmp(iface, "wl_shm"))
        g_shm = wl_registry_bind(reg, id, &wl_shm_interface, ver > 1 ? 1 : ver);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d;(void)r;(void)id; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

static void buf_release(void *data, struct wl_buffer *b)
{ (void)b; ((struct cli_stat *)data)->release_count++; }
static const struct wl_buffer_listener buf_l = { buf_release };

/* 通过共享内存把客户端统计传回父进程 */
static int run_client(const char *sock, struct cli_stat *sh)
{
    struct wl_display *d = wl_display_connect(sock);
    if (!d) return 1;
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(d);
    if (!g_comp || !g_shm) return 2;

    size_t sz = SIDE * SIDE * 4;
    int fd = memfd_create("ld-rel", 0);
    if (fd < 0) return 3;
    ftruncate(fd, (off_t)sz);
    unsigned char *p = mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return 3;
    for (int i = 0; i < SIDE*SIDE; i++) {
        p[i*4+0]=0; p[i*4+1]=0; p[i*4+2]=0xff; p[i*4+3]=0xff; /* 红 */
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(g_shm, fd, (int32_t)sz);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, SIDE, SIDE, SIDE*4,
                                                      WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buf, &buf_l, sh);
    struct wl_surface *s = wl_compositor_create_surface(g_comp);
    sh->client_alive = 1; /* 窗口已建，开始活跃期 */

    /* 多轮 commit/reuse：模拟 GTK 帧循环。每轮等 release 再复用同一 buffer。 */
    const int ROUNDS = 4;
    for (int r = 0; r < ROUNDS; r++) {
        wl_surface_attach(s, buf, 0, 0);
        wl_surface_damage(s, 0, 0, SIDE, SIDE);
        wl_surface_commit(s);
        /* 等父进程合成并发出 release */
        int target = sh->release_count + 1;
        int waited = 0;
        while (sh->release_count < target && waited < 200) {
            wl_display_roundtrip(d);
            usleep(10000);
            waited++;
        }
        fprintf(stderr, "[client] round %d: release_count=%d\n", r, sh->release_count);
    }

    sh->client_alive = 0; /* 以下为客户端主动收尾，不再计入"闪烁"判定 */
    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    wl_surface_destroy(s);
    wl_display_disconnect(d);
    munmap(p, sz);
    close(fd);
    return 0;
}

int main(void)
{
    char dir[] = "/tmp/ldreltestXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-rel-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }

    unsigned char *fbmem = calloc(FB_W*FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W*4 };

    struct cli_stat *sh = mmap(NULL, sizeof(*sh), PROT_READ|PROT_WRITE,
                               MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid == 0) { int rc = run_client("ld-rel-0", sh); _exit(rc); }

    int saw_window_all_time = 1;
    time_t t0 = time(NULL);
    while (time(NULL) - t0 < 8) {
        ld_wl_dispatch(wl, 5);
        memset(fbmem, 0, FB_W*FB_H*4);
        ld_wl_composite(wl, &fb);
        ld_wl_send_frames(wl);
        /* 客户端建窗后、主动收尾前，surface 应始终 mapped。
         * 这正是闪烁的反面：窗口不应在"收到 release / buffer 重建"之间消失。 */
        if (sh->client_alive && sh->release_count > 0 && !ld_wl_has_windows(wl))
            saw_window_all_time = 0;
        usleep(5000);
    }

    int child_rc = 0;
    waitpid(pid, &child_rc, 0);

    printf("client_rc=%d release_count=%d window_stayed_mapped=%s\n",
           child_rc, sh->release_count, saw_window_all_time ? "YES" : "NO");
    int pass = (child_rc == 0) && (sh->release_count >= 4) && saw_window_all_time;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");

    ld_wl_destroy(wl);
    free(fbmem);
    munmap(sh, sizeof(*sh));
    return pass ? 0 : 1;
}
