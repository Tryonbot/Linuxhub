/* subcompositor_test.c — 验证 Firefox 强依赖的 wl_subcompositor 协议。
 *
 * 场景：Firefox/GTK 启动时会 bind wl_subcompositor，并用 subsurface 做滚动条、
 * 视频叠层、弹出层。缺这个 global Gecko 直接退掉 Wayland 后端。
 *
 * 本测试：
 *  1) 客户端 bind wl_subcompositor global；
 *  2) 创建父 surface（红）+ 子 surface（绿），get_subsurface，set_position(20,10)；
 *  3) 都 commit；
 *  4) 父进程合成，断言：父窗口区域红色、子表面偏移区域绿色。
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
#define SIDE 60
#define WIN_X 30
#define WIN_Y 64
#define SUB_X 20
#define SUB_Y 10

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;
static struct wl_subcompositor *g_sub;

static void reg_global(void *data, struct wl_registry *reg, uint32_t id,
                       const char *iface, uint32_t ver)
{
    (void)data;
    if (!strcmp(iface, "wl_compositor"))
        g_comp = wl_registry_bind(reg, id, &wl_compositor_interface, ver > 5 ? 5 : ver);
    else if (!strcmp(iface, "wl_shm"))
        g_shm = wl_registry_bind(reg, id, &wl_shm_interface, ver > 1 ? 1 : ver);
    else if (!strcmp(iface, "wl_subcompositor"))
        g_sub = wl_registry_bind(reg, id, &wl_subcompositor_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d; (void)r; (void)id; }
static const struct wl_registry_listener reg_l = { reg_global, reg_remove };

struct shared {
    int sub_bound;
    int committed;
    int alive;
};

static void fill(struct wl_buffer *buf, unsigned char r, unsigned char g, unsigned char b)
{
    /* buffer 内容通过 shm 直接写；这里在 create_pool 前已填好，函数仅占位 */
    (void)buf;(void)r;(void)g;(void)b;
}

static int run_client(const char *sock, struct shared *sh)
{
    struct wl_display *d = wl_display_connect(sock);
    if (!d) return 1;
    struct wl_registry *reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &reg_l, NULL);
    wl_display_roundtrip(d);
    if (!g_comp || !g_shm || !g_sub) {
        fprintf(stderr, "[client] missing globals comp=%p shm=%p sub=%p\n",
                (void*)g_comp,(void*)g_shm,(void*)g_sub);
        return 2;
    }
    sh->sub_bound = 1;

    size_t sz = SIDE * SIDE * 4;
    /* 父 red */
    int fd1 = memfd_create("ldsub-parent", 0);
    ftruncate(fd1, (off_t)sz);
    unsigned char *p1 = mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_SHARED, fd1, 0);
    for (int i = 0; i < SIDE*SIDE; i++) { p1[i*4+0]=0; p1[i*4+1]=0; p1[i*4+2]=0xff; p1[i*4+3]=0xff; }
    /* 子 green */
    int fd2 = memfd_create("ldsub-child", 0);
    ftruncate(fd2, (off_t)sz);
    unsigned char *p2 = mmap(NULL, sz, PROT_READ|PROT_WRITE, MAP_SHARED, fd2, 0);
    for (int i = 0; i < SIDE*SIDE; i++) { p2[i*4+0]=0; p2[i*4+1]=0xff; p2[i*4+2]=0; p2[i*4+3]=0xff; }

    struct wl_shm_pool *pool1 = wl_shm_create_pool(g_shm, fd1, (int32_t)sz);
    struct wl_buffer *buf1 = wl_shm_pool_create_buffer(pool1, 0, SIDE, SIDE, SIDE*4, WL_SHM_FORMAT_ARGB8888);
    struct wl_shm_pool *pool2 = wl_shm_create_pool(g_shm, fd2, (int32_t)sz);
    struct wl_buffer *buf2 = wl_shm_pool_create_buffer(pool2, 0, SIDE, SIDE, SIDE*4, WL_SHM_FORMAT_ARGB8888);

    struct wl_surface *parent = wl_compositor_create_surface(g_comp);
    wl_surface_attach(parent, buf1, 0, 0);
    wl_surface_damage(parent, 0, 0, SIDE, SIDE);
    wl_surface_commit(parent);

    struct wl_surface *child = wl_compositor_create_surface(g_comp);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(g_sub, child, parent);
    wl_subsurface_set_position(sub, SUB_X, SUB_Y);
    wl_surface_attach(child, buf2, 0, 0);
    wl_surface_damage(child, 0, 0, SIDE, SIDE);
    wl_surface_commit(child);
    wl_display_roundtrip(d);

    sh->committed = 1;
    sh->alive = 1;
    usleep(1500000);
    sh->alive = 0;

    wl_subsurface_destroy(sub);
    wl_surface_destroy(parent);
    wl_surface_destroy(child);
    wl_buffer_destroy(buf1); wl_buffer_destroy(buf2);
    wl_shm_pool_destroy(pool1); wl_shm_pool_destroy(pool2);
    wl_display_disconnect(d);
    munmap(p1, sz); munmap(p2, sz);
    close(fd1); close(fd2);
    return 0;
}

/* 读 framebuffer 某点 (x,y) 的 RGB */
static void px(unsigned char *fb, int fbstride, int x, int y, unsigned char *r, unsigned char *g, unsigned char *b)
{
    unsigned char *p = fb + (size_t)y*fbstride + (size_t)x*4;
    *b=p[0]; *g=p[1]; *r=p[2];
}

int main(void)
{
    char dir[] = "/tmp/ldsubtestXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-sub-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }

    unsigned char *fbmem = calloc(FB_W*FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W*4 };

    struct shared *sh = mmap(NULL, sizeof(*sh), PROT_READ|PROT_WRITE,
                             MAP_SHARED|MAP_ANONYMOUS, -1, 0);
    memset(sh, 0, sizeof(*sh));

    pid_t pid = fork();
    if (pid == 0) { int rc = run_client("ld-sub-0", sh); _exit(rc); }

    int saw_red = 0, saw_green_at_offset = 0, tested = 0;
    time_t t0 = time(NULL);
    while (time(NULL) - t0 < 4) {
        ld_wl_dispatch(wl, 5);
        memset(fbmem, 0, FB_W*FB_H*4);
        ld_wl_composite(wl, &fb);
        ld_wl_send_frames(wl);

        if (sh->committed && sh->alive) {
            tested = 1;
            unsigned char r,g,b;
            /* 父窗口左上角区域应红 */
            px(fbmem, FB_W*4, WIN_X+2, WIN_Y+2, &r,&g,&b);
            if (r>200 && g<60 && b<60) saw_red = 1;
            /* 子表面区域（父+偏移）应绿 */
            px(fbmem, FB_W*4, WIN_X+SUB_X+2, WIN_Y+SUB_Y+2, &r,&g,&b);
            if (g>200 && r<60 && b<60) saw_green_at_offset = 1;
        }
        usleep(5000);
    }

    int child_rc = 0;
    waitpid(pid, &child_rc, 0);

    printf("child_rc=%d sub_bound=%s tested=%s saw_red=%s saw_green_at_offset=%s\n",
           child_rc, sh->sub_bound?"YES":"NO", tested?"YES":"NO",
           saw_red?"YES":"NO", saw_green_at_offset?"YES":"NO");
    int pass = (child_rc==0) && sh->sub_bound && tested && saw_red && saw_green_at_offset;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");

    ld_wl_destroy(wl);
    free(fbmem);
    munmap(sh, sizeof(*sh));
    return pass ? 0 : 1;
}
