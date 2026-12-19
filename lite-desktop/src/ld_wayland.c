/* ld_wayland.c - 内嵌最小 Wayland compositor。
 *
 * 服务端全局：wl_compositor / wl_shm / wl_seat / wl_output / xdg_wm_base
 * 客户端接口：wl_surface / wl_buffer / wl_shm_pool / wl_callback /
 *             wl_pointer / wl_keyboard / wl_touch / xdg_surface /
 *             xdg_toplevel / xdg_positioner
 *
 * 合成：wl_shm 提交的 ARGB8888/XRGB8888 buffer 由软件 blit 到 ld_fb
 * (WD dmabuf)。无 wlroots / GBM / EGL，全部 CPU，占用极小。
 */
#include "ld_wayland.h"

#include <wayland-server-core.h>
#include <wayland-server.h>
#include "wayland-server-protocol.h"
#include "xdg-shell-protocol.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include "ld_keymap.h"

/* ---------- 内部：buffer 元数据（挂在 wl_buffer 的 user_data 上） ---------- */
typedef struct buf_meta {
    struct wl_resource *buffer_res; /* wl_buffer resource，用于发 release */
    void   *pixels;                 /* 指向 shm pool mmap 区 + offset */
    int     width, height, stride;
    uint32_t format;
    struct wl_listener destroy_l;   /* buffer 销毁时清理 surface 引用 */
    ld_wl_surface_t *surface;       /* attach 到哪个 surface（attach 时填） */
    bool    released;               /* 当前这一轮是否已发 release（幂等去重） */
} buf_meta_t;

typedef struct {
    void   *base;
    size_t  size;
    int     fd;
} shm_pool_t;

/* 每个客户端各有一套 seat 设备 resource。多客户端下绝不能用全局单例发事件，
 * 否则会把 client A 的 enter/key 发给 client B 的 surface → 事件丢弃/客户端被杀。 */
typedef struct ld_client_input {
    struct wl_client *client;
    ld_wl_t *owner;
    struct wl_resource *pointer_res;
    struct wl_resource *keyboard_res;
    struct wl_resource *touch_res;
    struct wl_listener destroy_l;
    struct ld_client_input *next;
} ld_client_input_t;

/* ld_wl_t.inputs 在头文件里是 void*，此处取强类型链表头 */
#define WL_INPUTS(wl) ((ld_client_input_t *)((wl)->inputs))

/* ---------- 前向 ---------- */
static void xdg_surface_configure(ld_wl_surface_t *s);
static void buffer_release(buf_meta_t *m);

/* ---------- 通用工具 ---------- */
static ld_wl_surface_t *surf(struct wl_resource *r)
{
    return r ? (ld_wl_surface_t *)wl_resource_get_user_data(r) : NULL;
}
static uint32_t next_serial(ld_wl_t *wl) { return ++wl->serial; }

/* ---------- 按客户端管理 seat 设备 resource ----------
 * 每个客户端的 pointer/keyboard/touch 是独立 resource；给某个 surface 发事件时，
 * 必须取该 surface 所属客户端的 resource。全局单例会在多客户端下串台。 */
static void client_input_destroy_handler(struct wl_listener *listener, void *data)
{
    (void)data;
    ld_client_input_t *ci = wl_container_of(listener, ci, destroy_l);
    /* client 已销毁，其 resource 全部失效；从 owner 链表摘除并清理 */
    ld_wl_t *wl = ci->owner;
    if (wl) {
        ld_client_input_t *head = WL_INPUTS(wl); ld_client_input_t **pp = &head;
        while (*pp && *pp != ci) pp = &(*pp)->next;
        if (*pp == ci) { *pp = ci->next; wl->inputs = head; }
        /* 若焦点 surface 属于该 client，清掉悬空焦点 */
        for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next) {
            if (s->resource && wl_resource_get_client(s->resource) == ci->client) {
                if (wl->focused == s) wl->focused = NULL;
                if (wl->pointer_focus == s) wl->pointer_focus = NULL;
                if (wl->kb_focus_surf == s->resource) wl->kb_focus_surf = NULL;
            }
        }
    }
    ci->pointer_res = NULL;
    ci->keyboard_res = NULL;
    ci->touch_res = NULL;
    ci->client = NULL;
    wl_list_remove(&ci->destroy_l.link);
    free(ci);
}

static ld_client_input_t *input_for_client(ld_wl_t *wl, struct wl_client *client)
{
    if (!wl || !client) return NULL;
    for (ld_client_input_t *ci = WL_INPUTS(wl); ci; ci = ci->next)
        if (ci->client == client) return ci;
    ld_client_input_t *ci = calloc(1, sizeof(*ci));
    if (!ci) return NULL;
    ci->client = client;
    ci->owner = wl;
    wl_list_init(&ci->destroy_l.link);
    ci->destroy_l.notify = client_input_destroy_handler;
    wl_client_add_destroy_listener(client, &ci->destroy_l);
    ci->next = WL_INPUTS(wl);
    wl->inputs = ci;
    return ci;
}

/* 取某个客户端的 input 条目（不创建），找不到返回 NULL */
static ld_client_input_t *find_client_input(ld_wl_t *wl, struct wl_client *client)
{
    if (!wl || !client) return NULL;
    for (ld_client_input_t *ci = WL_INPUTS(wl); ci; ci = ci->next)
        if (ci->client == client) return ci;
    return NULL;
}

/* 创建一个只读、可 mmap 的 fd，内容是 XKB keymap 文本。
 * wl_keyboard.keymap 要求 fd 的内容客户端能映射；memfd 最合适，
 * 某些容器 seccomp 禁用 memfd_create 时回退到 tmpfile+unlink。 */
static int make_keymap_fd(void)
{
    int fd = -1;
#ifdef __linux__
    fd = memfd_create("ld-keymap", 0);
#endif
    if (fd < 0) {
        char path[] = "/tmp/ld-keymap-XXXXXX";
        fd = mkstemp(path);
        if (fd >= 0) unlink(path);
    }
    if (fd < 0) return -1;
    const unsigned char *p = ld_keymap_xkb;
    size_t remain = sizeof(ld_keymap_xkb) - 1; /* 去掉末尾 NUL */
    while (remain) {
        ssize_t n = write(fd, p, remain);
        if (n <= 0) { close(fd); return -1; }
        p += n; remain -= (size_t)n;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

/* ================================================================
 * wl_buffer
 * ================================================================ */
static void bufmeta_destroy_handler(struct wl_listener *listener, void *void_data)
{
    (void)void_data;
    buf_meta_t *m = wl_container_of(listener, m, destroy_l);
    if (m->surface) {
        ld_wl_surface_t *s = m->surface;
        /* wl_buffer 被销毁只断开元数据反向引用，绝不碰 surface 的显示与命中状态。
         * commit 时像素已拷进 s->frame 私有缓冲、尺寸存在 s->buf_w/buf_h，均不
         * 依赖这块 buffer。GTK/VTE 每帧"销毁旧 buffer、重建新 buffer"时，窗口
         * 依旧持续显示、持续可点击 —— 这正是"点不到终端/终端闪/键盘焦点切不过去"
         * 三个连锁现象的根治点。窗口取消映射只由 set_minimized / surface 销毁处理。 */
        if (s->buffer_meta == m) s->buffer_meta = NULL;
        if (s->attached_meta == m) s->attached_meta = NULL;
        m->surface = NULL;
    }
    wl_list_remove(&m->destroy_l.link);
    free(m);
}

static void buffer_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r); /* 触发 destroy_l -> bufmeta_destroy_handler */
}

static const struct wl_buffer_interface buffer_impl = {
    .destroy = buffer_destroy,
};

/* ================================================================
 * wl_shm_pool
 * ================================================================ */
static void shm_pool_res_destroy(struct wl_resource *r)
{
    shm_pool_t *p = (shm_pool_t *)wl_resource_get_user_data(r);
    if (p) {
        if (p->base && p->base != MAP_FAILED) munmap(p->base, p->size);
        if (p->fd >= 0) close(p->fd);
        free(p);
    }
}

static void shm_pool_create_buffer(struct wl_client *client, struct wl_resource *r,
                                   uint32_t id, int32_t offset, int32_t w, int32_t h,
                                   int32_t stride, uint32_t format)
{
    shm_pool_t *pool = (shm_pool_t *)wl_resource_get_user_data(r);
    (void)client;

    struct wl_resource *bres = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!bres) { wl_client_post_no_memory(client); return; }

    buf_meta_t *m = calloc(1, sizeof(*m));
    if (!m) { wl_resource_destroy(bres); wl_client_post_no_memory(client); return; }

    m->buffer_res = bres;  /* 保存 resource，合成完像素后用它发 wl_buffer.release */
    m->width = w; m->height = h; m->stride = stride; m->format = format;
    m->pixels = (pool && pool->base && pool->base != MAP_FAILED)
              ? (unsigned char *)pool->base + offset : NULL;
    m->destroy_l.notify = bufmeta_destroy_handler;
    wl_resource_add_destroy_listener(bres, &m->destroy_l);

    wl_resource_set_implementation(bres, &buffer_impl, m, NULL);
}

static void shm_pool_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }

static void shm_pool_resize(struct wl_client *c, struct wl_resource *r, int32_t size)
{ (void)c; (void)r; (void)size; /* 最小实现：不支持运行中扩容 */ }

static const struct wl_shm_pool_interface shm_pool_impl = {
    .create_buffer = shm_pool_create_buffer,
    .destroy = shm_pool_destroy,
    .resize = shm_pool_resize,
};

/* ================================================================
 * wl_shm
 * ================================================================ */
static void shm_create_pool(struct wl_client *client, struct wl_resource *r,
                            uint32_t id, int fd, int32_t size)
{
    (void)r; (void)client;
    if (size <= 0) { close(fd); return; }

    void *base = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { close(fd); return; }

    shm_pool_t *pool = calloc(1, sizeof(*pool));
    if (!pool) { munmap(base, (size_t)size); close(fd); wl_client_post_no_memory(client); return; }
    pool->base = base;
    pool->size = (size_t)size;
    pool->fd = dup(fd);
    close(fd);

    struct wl_resource *pr = wl_resource_create(client, &wl_shm_pool_interface, 1, id);
    if (!pr) { shm_pool_res_destroy((struct wl_resource *)0); /* noop */ free(pool); return; }
    wl_resource_set_implementation(pr, &shm_pool_impl, pool, shm_pool_res_destroy);
}

static const struct wl_shm_interface shm_impl = {
    .create_pool = shm_create_pool,
};

/* ================================================================
 * wl_buffer.release
 * 合成器"用完了这块 buffer 的像素"后必须通知客户端，客户端才会把它放回
 * 可复用池。从没发过 release 时，GTK/Qt 认为所有 buffer 都被合成器占用，
 * 只能不停 destroy + create 新 buffer；每次 destroy 又会牵动 surface 状态，
 * 这就是整屏闪烁的根源。released 标志保证同一块 buffer 只发一次。 */
static void buffer_release(buf_meta_t *m)
{
    if (!m || m->released || !m->buffer_res) return;
    m->released = true;
    wl_buffer_send_release(m->buffer_res);
}

/* ================================================================
 * wl_surface
 * ================================================================ */
static void surface_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    ld_wl_surface_t *s = surf(r);
    if (s) s->destroyed = true;
    wl_resource_destroy(r);
}

static void surface_resource_destroy(struct wl_resource *r)
{
    ld_wl_surface_t *s = surf(r);
    if (!s) return;
    ld_wl_t *wl = s->owner;
    /* 清理 callback */
    ld_frame_cb_t *cb = s->callbacks;
    while (cb) { ld_frame_cb_t *n = cb->next; wl_resource_destroy(cb->res); free(cb); cb = n; }
    s->callbacks = NULL;
    /* 从栈链表摘除 */
    if (wl) {
        ld_wl_surface_t **pp = &wl->surfaces;
        while (*pp && *pp != s) pp = &(*pp)->next;
        if (*pp == s) *pp = s->next;
        if (wl->focused == s) wl->focused = NULL;
        if (wl->pointer_focus == s) wl->pointer_focus = NULL;
    }
    /* 让 buffer meta 不再指回本 surface */
    if (s->attached_meta) ((buf_meta_t *)s->attached_meta)->surface = NULL;
    if (s->buffer_meta)  ((buf_meta_t *)s->buffer_meta)->surface = NULL;
    free(s->frame);
    free(s);
}

static void surface_attach(struct wl_client *c, struct wl_resource *r,
                           struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)c; (void)x; (void)y;
    ld_wl_surface_t *s = surf(r);
    if (!s) return;
    if (!buffer) { s->attached_meta = NULL; return; }
    buf_meta_t *m = (buf_meta_t *)wl_resource_get_user_data(buffer);
    if (!m) return;
    m->surface = s;
    s->attached_meta = m;
}

static void surface_damage(struct wl_client *c, struct wl_resource *r,
                           int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; /* 全屏重绘，忽略脏区 */ }

static void surface_damage_buffer(struct wl_client *c, struct wl_resource *r,
                                  int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }

static void surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t callback)
{
    struct wl_resource *cbres = wl_resource_create(c, &wl_callback_interface, 1, callback);
    if (!cbres) { wl_client_post_no_memory(c); return; }
    ld_wl_surface_t *s = surf(r);
    if (!s) { wl_resource_destroy(cbres); return; }
    ld_frame_cb_t *cb = calloc(1, sizeof(*cb));
    if (!cb) { wl_resource_destroy(cbres); wl_client_post_no_memory(c); return; }
    cb->res = cbres;
    cb->next = s->callbacks;
    s->callbacks = cb;
}

static void surface_set_opaque_region(struct wl_client *c, struct wl_resource *r,
                                      struct wl_resource *region)
{ (void)c;(void)r;(void)region; }

static void surface_set_input_region(struct wl_client *c, struct wl_resource *r,
                                     struct wl_resource *region)
{ (void)c;(void)r;(void)region; }

static void surface_commit(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    ld_wl_surface_t *s = surf(r);
    if (!s || s->destroyed) return;
    if (s->attached_meta) {
        buf_meta_t *m = (buf_meta_t *)s->attached_meta;
        /* 若新提交的 buffer 与当前显示的是同一块（客户端收到 release 后复用），
         * 说明它重新被合成器占用：清除已 release 标志，等本帧合成完再 release 一次。 */
        if (m->released) m->released = false;
        s->buffer_meta = m;
        s->buf_w = m->width;
        s->buf_h = m->height;
        s->stride = m->stride;
        s->format = m->format;

        /* 把像素拷进私有缓冲。这是"点击落点/终端闪/键盘焦点"三个连锁 bug 的根治点：
         * 客户端（GTK/VTE）常在下一帧就销毁这块 buffer；若直接借用 m->pixels，
         * destroy 后 pixels 悬空、buf_w 清零，窗口既不显示也命中不到 → 点击被桌面
         * 吞掉、焦点切不过去。拷成私有副本后，窗口内容与命中盒在 commit 之后就
         * 与 buffer 生命周期彻底解耦。 */
        size_t need = (m->stride > 0 && m->height > 0 && m->pixels)
                    ? (size_t)m->stride * (size_t)m->height : 0;
        if (need > 0) {
            if (s->frame_cap < need) {
                uint8_t *nf = realloc(s->frame, need);
                if (nf) { s->frame = nf; s->frame_cap = need; }
            }
            if (s->frame && s->frame_cap >= need) {
                memcpy(s->frame, m->pixels, need);
                s->pixels = s->frame;
                s->mapped = true;
            } else {
                /* 分配失败：保守起见保留上一帧内容，不清空显示 */
            }
        }
        s->attached_meta = NULL;
    }
}

static void surface_set_buffer_transform(struct wl_client *c, struct wl_resource *r, int32_t t)
{ (void)c;(void)r;(void)t; }
static void surface_set_buffer_scale(struct wl_client *c, struct wl_resource *r, int32_t sc)
{ (void)c;(void)r;(void)sc; }
static void surface_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{ (void)c;(void)r;(void)x;(void)y; }

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_opaque_region,
    .set_input_region = surface_set_input_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

/* ================================================================
 * wl_compositor
 * ================================================================ */
static void compositor_create_surface(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    ld_wl_t *wl = (ld_wl_t *)wl_resource_get_user_data(r);
    struct wl_resource *sres = wl_resource_create(client, &wl_surface_interface, 5, id);
    if (!sres) { wl_client_post_no_memory(client); return; }
    ld_wl_surface_t *s = calloc(1, sizeof(*s));
    if (!s) { wl_resource_destroy(sres); wl_client_post_no_memory(client); return; }
    s->resource = sres;
    s->owner = wl;
    s->x = 30; s->y = 64;
    s->win_w = 0; s->win_h = 0; /* configure 时按屏幕比例给默认值 */
    wl_resource_set_implementation(sres, &surface_impl, s, surface_resource_destroy);

    ld_wl_surface_t **pp = &wl->surfaces;
    while (*pp) pp = &(*pp)->next;
    *pp = s;
    wl->focused = s; /* 新窗口自动获得焦点 */
}

/* wl_region:GTK/Qt 一定会用 opaque_region 与 input_region。之前这里是空函数，
 * 没有真正创建 resource，客户端随后发 add/destroy 时服务端报
 * "invalid object N" 并断连（Error 22）。这里给出合法的空实现：
 * 区域形状我们不做精确裁剪，但资源必须存在且请求必须可 dispatch。 */
static void region_add(struct wl_client *c, struct wl_resource *r,
                       int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void region_subtract(struct wl_client *c, struct wl_resource *r,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void region_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }
static const struct wl_region_interface region_impl = {
    .destroy = region_destroy,
    .add = region_add,
    .subtract = region_subtract,
};

static void compositor_create_region(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    (void)r;
    struct wl_resource *rr = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!rr) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(rr, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

/* ================================================================
 * wl_subcompositor —— Firefox/GTK 的强依赖。
 * 子表面用于滚动条、视频叠层、弹出层、输入框光标等。Gecko 启动时会
 * wl_registry_bind("wl_subcompositor")，缺这个 global 会直接退掉 Wayland 后端。
 * 实现最小可用集：get_subsurface + set_position；合成时按父 surface 定位。
 * ================================================================ */
static void subsurf_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }
static void subsurf_set_position(struct wl_client *c, struct wl_resource *r,
                                 int32_t x, int32_t y)
{
    (void)c;
    ld_wl_surface_t *s = surf(r);
    if (s) { s->sub_x = x; s->sub_y = y; }
}
static void subsurf_place_above(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *sibling)
{ (void)c;(void)r;(void)sibling; }
static void subsurf_place_below(struct wl_client *c, struct wl_resource *r,
                                struct wl_resource *sibling)
{ (void)c;(void)r;(void)sibling; }
static void subsurf_set_sync(struct wl_client *c, struct wl_resource *r)
{ (void)c;(void)r; }
static void subsurf_set_desync(struct wl_client *c, struct wl_resource *r)
{ (void)c;(void)r; }
static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = subsurf_destroy,
    .set_position = subsurf_set_position,
    .place_above = subsurf_place_above,
    .place_below = subsurf_place_below,
    .set_sync = subsurf_set_sync,
    .set_desync = subsurf_set_desync,
};

static void subcomp_destroy(struct wl_client *c, struct wl_resource *r)
{ (void)c; wl_resource_destroy(r); }
static void subcomp_get_subsurface(struct wl_client *client, struct wl_resource *r,
                                   uint32_t id, struct wl_resource *surface,
                                   struct wl_resource *parent)
{
    (void)r;
    ld_wl_surface_t *s = surf(surface);
    ld_wl_surface_t *p = surf(parent);
    if (!s || !p) { wl_client_post_no_memory(client); return; }
    struct wl_resource *sr = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!sr) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(sr, &subsurface_impl, s, NULL);
    s->is_subsurface = true;
    s->sub_parent = p;
    s->sub_x = 0; s->sub_y = 0;
}
static const struct wl_subcompositor_interface subcomp_impl = {
    .destroy = subcomp_destroy,
    .get_subsurface = subcomp_get_subsurface,
};
static void bind_subcompositor(struct wl_client *client, void *data,
                               uint32_t ver, uint32_t id)
{
    (void)ver;(void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_subcompositor_interface, 1, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &subcomp_impl, NULL, NULL);
}

/* ================================================================
 * xdg_positioner
 * ================================================================ */
static void pos_destroy(struct wl_client *c, struct wl_resource *r){ (void)c; wl_resource_destroy(r); }
static void pos_set_size(struct wl_client *c, struct wl_resource *r,int32_t w,int32_t h){(void)c;(void)r;(void)w;(void)h;}
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r,int32_t x,int32_t y,int32_t w,int32_t h){(void)c;(void)r;(void)x;(void)y;(void)w;(void)h;}
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r,uint32_t a){(void)c;(void)r;(void)a;}
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r,uint32_t g){(void)c;(void)r;(void)g;}
static void pos_set_constraint(struct wl_client *c, struct wl_resource *r,uint32_t a){(void)c;(void)r;(void)a;}
static void pos_set_offset(struct wl_client *c, struct wl_resource *r,int32_t x,int32_t y){(void)c;(void)r;(void)x;(void)y;}
static void pos_set_reactive(struct wl_client *c, struct wl_resource *r){(void)c;(void)r;}
static void pos_set_parent_size(struct wl_client *c, struct wl_resource *r,int32_t w,int32_t h){(void)c;(void)r;(void)w;(void)h;}
static void pos_set_parent_configure(struct wl_client *c, struct wl_resource *r,uint32_t s){(void)c;(void)r;(void)s;}

static const struct xdg_positioner_interface xdg_positioner_impl = {
    .destroy = pos_destroy,
    .set_size = pos_set_size,
    .set_anchor_rect = pos_set_anchor_rect,
    .set_anchor = pos_set_anchor,
    .set_gravity = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint,
    .set_offset = pos_set_offset,
    .set_reactive = pos_set_reactive,
    .set_parent_size = pos_set_parent_size,
    .set_parent_configure = pos_set_parent_configure,
};

/* ================================================================
 * xdg_toplevel
 * ================================================================ */
static void toplevel_destroy(struct wl_client *c, struct wl_resource *r){ (void)c; wl_resource_destroy(r); }
static void toplevel_set_parent(struct wl_client *c, struct wl_resource *r,struct wl_resource *p){(void)c;(void)r;(void)p;}
static void toplevel_set_title(struct wl_client *c, struct wl_resource *r,const char *title)
{ (void)c; ld_wl_surface_t *s=surf(r); if(s&&title) snprintf(s->title,sizeof(s->title),"%s",title); }
static void toplevel_set_appid(struct wl_client *c, struct wl_resource *r,const char *id)
{ (void)c; ld_wl_surface_t *s=surf(r); if(s&&id) snprintf(s->app_id,sizeof(s->app_id),"%s",id); }
static void toplevel_show_menu(struct wl_client *c,struct wl_resource *r,struct wl_resource *seat,uint32_t serial,int32_t x,int32_t y){(void)c;(void)r;(void)seat;(void)serial;(void)x;(void)y;}
static void toplevel_move(struct wl_client *c,struct wl_resource *r,struct wl_resource *s,uint32_t serial){(void)c;(void)r;(void)s;(void)serial;}
static void toplevel_resize(struct wl_client *c,struct wl_resource *r,struct wl_resource *s,uint32_t serial,uint32_t edges){(void)c;(void)r;(void)s;(void)serial;(void)edges;}
static void toplevel_set_max(struct wl_client *c,struct wl_resource *r,int32_t w,int32_t h){(void)c;(void)r;(void)w;(void)h;}
static void toplevel_set_min(struct wl_client *c,struct wl_resource *r,int32_t w,int32_t h){(void)c;(void)r;(void)w;(void)h;}
static void toplevel_set_maximized(struct wl_client *c,struct wl_resource *r){(void)c;(void)r;}
static void toplevel_unset_maximized(struct wl_client *c,struct wl_resource *r){(void)c;(void)r;}
static void toplevel_set_fullscreen(struct wl_client *c,struct wl_resource *r,struct wl_resource *o){(void)c;(void)r;(void)o;}
static void toplevel_unset_fullscreen(struct wl_client *c,struct wl_resource *r){(void)c;(void)r;}
static void toplevel_set_minimized(struct wl_client *c,struct wl_resource *r)
{ (void)c; ld_wl_surface_t *s=surf(r); if(s) s->mapped=false; }

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_title,
    .set_app_id = toplevel_set_appid,
    .show_window_menu = toplevel_show_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max,
    .set_min_size = toplevel_set_min,
    .set_maximized = toplevel_set_maximized,
    .unset_maximized = toplevel_unset_maximized,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_unset_fullscreen,
    .set_minimized = toplevel_set_minimized,
};

/* ================================================================
 * xdg_surface
 * ================================================================ */
static void xdg_surface_configure(ld_wl_surface_t *s)
{
    if (!s->xdg_toplevel_res || !s->xdg_surface_res || !s->owner) return;
    ld_wl_t *wl = s->owner;
    int w = s->win_w > 0 ? s->win_w : wl->width * 55 / 100;
    int h = s->win_h > 0 ? s->win_h : wl->height * 45 / 100;
    /* states 必须是初始化过的 wl_array，不能传 NULL：libwayland 对 array 类型
     * 不做 NULL 容忍，传 NULL 会 "error marshalling arguments for configure
     * (signature iia): null value passed for arg 2"，GTK/Qt 客户端随即断连。
     * 裸 C 测试客户端不检查这个字段所以之前没暴露。 */
    struct wl_array states;
    wl_array_init(&states);
    xdg_toplevel_send_configure(s->xdg_toplevel_res, w, h, &states);
    uint32_t serial = next_serial(wl);
    xdg_surface_send_configure(s->xdg_surface_res, serial);
    s->pending_configure_serial = serial;
}

static void xdg_surf_destroy(struct wl_client *c, struct wl_resource *r){ (void)c; wl_resource_destroy(r); }
static void xdg_surf_get_toplevel(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    ld_wl_surface_t *s = surf(r);
    if (!s) return;
    struct wl_resource *tr = wl_resource_create(client, &xdg_toplevel_interface, 7, id);
    if (!tr) { wl_client_post_no_memory(client); return; }
    /* xdg_toplevel 回调的 user_data 也用 surface */
    wl_resource_set_implementation(tr, &xdg_toplevel_impl, s, NULL);
    s->xdg_toplevel_res = tr;
    xdg_surface_configure(s);
}
static void xdg_surf_get_popup(struct wl_client *c,struct wl_resource *r,uint32_t id,struct wl_resource *p,struct wl_resource *pos){(void)c;(void)r;(void)id;(void)p;(void)pos;}
static void xdg_surf_set_geometry(struct wl_client *c,struct wl_resource *r,int32_t x,int32_t y,int32_t w,int32_t h)
{ (void)c;(void)x;(void)y; ld_wl_surface_t *s=surf(r); if(s&&w>0&&h>0){s->win_w=w;s->win_h=h;} }
static void xdg_surf_ack(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{ (void)c; ld_wl_surface_t *s=surf(r); if(s&&serial==s->pending_configure_serial) s->configure_acked=true; }

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surf_destroy,
    .get_toplevel = xdg_surf_get_toplevel,
    .get_popup = xdg_surf_get_popup,
    .set_window_geometry = xdg_surf_set_geometry,
    .ack_configure = xdg_surf_ack,
};

/* ================================================================
 * xdg_wm_base
 * ================================================================ */
static void xdg_pong(struct wl_client *c, struct wl_resource *r,uint32_t serial){(void)c;(void)r;(void)serial;}
static void xdg_wm_destroy(struct wl_client *c, struct wl_resource *r){ (void)c; wl_resource_destroy(r); }
static void xdg_wm_create_pos(struct wl_client *client, struct wl_resource *r,uint32_t id)
{ (void)r;
    struct wl_resource *pr = wl_resource_create(client,&xdg_positioner_interface,7,id);
    if(!pr){wl_client_post_no_memory(client);return;}
    wl_resource_set_implementation(pr,&xdg_positioner_impl,NULL,NULL);
}
static void xdg_wm_get_xdg_surface(struct wl_client *client, struct wl_resource *r,
                                   uint32_t id, struct wl_resource *surface)
{
    (void)r;
    ld_wl_surface_t *s = surf(surface);
    if (!s) return;
    struct wl_resource *xr = wl_resource_create(client,&xdg_surface_interface,7,id);
    if(!xr){wl_client_post_no_memory(client);return;}
    wl_resource_set_implementation(xr,&xdg_surface_impl,s,NULL);
    s->xdg_surface_res = xr;
}
static const struct xdg_wm_base_interface xdg_wm_base_impl = {
    .destroy = xdg_wm_destroy,
    .pong = xdg_pong,
    .create_positioner = xdg_wm_create_pos,
    .get_xdg_surface = xdg_wm_get_xdg_surface,
};

/* ================================================================
 * wl_seat
 * ================================================================ */
/* seat 子设备必须有合法的 implementation。传 NULL 会让 libwayland 在客户端
 * 发请求（如 set_cursor / release）时无法 dispatch，直接报错并断连：
 *   "Error 22 (Invalid argument) dispatching to Wayland display"
 * GTK 等大型 toolkit 一定会发这些请求，所以这里提供 no-op 实现。 */
static void dev_noop(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void pointer_set_cursor(struct wl_client *c, struct wl_resource *r,
                               uint32_t serial, struct wl_resource *cursor_sres,
                               int32_t x, int32_t y)
{
    (void)c;(void)r;(void)serial;(void)x;(void)y;
    /* GTK 把光标图片 attach 到一个 wl_surface 并 commit，然后才用 set_cursor
     * 把它交给合成器当鼠标指针。我们不渲染系统光标，但必须认出这个 surface：
     * 否则它会作为普通窗口混进 surfaces 链表——被 blit 到屏幕上（用户看到凭空
     * 出现的"鼠标指针"），又参与命中测试抢占点击和键盘焦点，导致"打开文件过
     * 一会就控制不了"。标记为 cursor 后合成/命中/焦点全部跳过它。 */
    ld_wl_surface_t *cs = surf(cursor_sres);
    if (cs) cs->is_cursor = true;
}
static const struct wl_pointer_interface pointer_impl = {
    .release = dev_noop, .set_cursor = pointer_set_cursor,
};
static const struct wl_keyboard_interface keyboard_impl = {
    .release = dev_noop,
};
static const struct wl_touch_interface touch_impl = {
    .release = dev_noop,
};

static void seat_get_pointer(struct wl_client *client,struct wl_resource *r,uint32_t id)
{
    struct wl_resource *pr = wl_resource_create(client,&wl_pointer_interface,5,id);
    if(!pr){wl_client_post_no_memory(client);return;}
    wl_resource_set_implementation(pr,&pointer_impl,wl_resource_get_user_data(r),NULL);
    ld_wl_t *wl=(ld_wl_t*)wl_resource_get_user_data(r);
    if (wl) {
        ld_client_input_t *ci = input_for_client(wl, client);
        if (ci) ci->pointer_res = pr;
        wl->pointer_res = pr; /* 兼容 */
    }
}
static void seat_get_keyboard(struct wl_client *client,struct wl_resource *r,uint32_t id)
{
    struct wl_resource *kr = wl_resource_create(client,&wl_keyboard_interface,5,id);
    if(!kr){wl_client_post_no_memory(client);return;}
    wl_resource_set_implementation(kr,&keyboard_impl,wl_resource_get_user_data(r),NULL);
    ld_wl_t *wl=(ld_wl_t*)wl_resource_get_user_data(r);
    if (wl) {
        ld_client_input_t *ci = input_for_client(wl, client);
        if (ci) ci->keyboard_res = kr;
        wl->keyboard_res = kr; /* 兼容 */
    }

    /* 客户端拿到 keyboard 后必须立刻收到 keymap，否则 GTK/VTE 无法把
     * keycode 翻译成字符（终端表现为"按键没反应"）。 */
    int kfd = make_keymap_fd();
    if (kfd >= 0) {
        wl_keyboard_send_keymap(kr, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                kfd, (uint32_t)(sizeof(ld_keymap_xkb) - 1));
        close(kfd); /* libwayland 在 send 时 dup 一份 */
    }
    /* 必须发 repeat_info，否则 GDK3 回退查 GSettings 的 keyboard repeat 键，
     * 容器里该 schema 缺失会触发 GLib-GIO-ERROR 致命错误，GTK 应用直接崩溃，
     * 表现为"终端打不了字"。rate=0 表示禁用重复。 */
    wl_keyboard_send_repeat_info(kr, 0, 0);
    if (wl) wl_keyboard_send_modifiers(kr, next_serial(wl), 0, 0, 0, 0);
}
static void seat_get_touch(struct wl_client *client,struct wl_resource *r,uint32_t id)
{
    struct wl_resource *tr = wl_resource_create(client,&wl_touch_interface,5,id);
    if(!tr){wl_client_post_no_memory(client);return;}
    wl_resource_set_implementation(tr,&touch_impl,wl_resource_get_user_data(r),NULL);
    ld_wl_t *wl=(ld_wl_t*)wl_resource_get_user_data(r);
    if (wl) {
        ld_client_input_t *ci = input_for_client(wl, client);
        if (ci) ci->touch_res = tr;
        wl->touch_res = tr; /* 兼容 */
    }
}
static void seat_release(struct wl_client *c,struct wl_resource *r){(void)c;wl_resource_destroy(r);}
static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release,
};

/* ================================================================
 * wl_output
 * ================================================================ */
static void output_release(struct wl_client *c,struct wl_resource *r){(void)c;wl_resource_destroy(r);}
static const struct wl_output_interface output_impl = { .release = output_release };

/* ================================================================
 * 全局绑定
 * ================================================================ */
static void bind_compositor(struct wl_client *client,void *data,uint32_t ver,uint32_t id)
{
    (void)ver;
    struct wl_resource *r=wl_resource_create(client,&wl_compositor_interface,5,id);
    wl_resource_set_implementation(r,&compositor_impl,data,NULL);
}
static void bind_shm(struct wl_client *client,void *data,uint32_t ver,uint32_t id)
{
    (void)ver;(void)data;
    struct wl_resource *r=wl_resource_create(client,&wl_shm_interface,1,id);
    wl_resource_set_implementation(r,&shm_impl,NULL,NULL);
    wl_shm_send_format(r,WL_SHM_FORMAT_ARGB8888);
    wl_shm_send_format(r,WL_SHM_FORMAT_XRGB8888);
}
/* ================================================================
 * wl_data_device_manager —— GDK3 绑定 wl_seat 的硬性前置条件。
 * GDK3 在 gdk_registry_handle_global 里要求 wl_data_device_manager 存在，
 * 否则会 postpone wl_seat 的绑定且永不执行 → GTK 应用拿不到 pointer/keyboard。
 * 这里提供最小可用实现：global 存在 + 能创建空 data_device/data_source 即可。
 * ================================================================ */
static void dd_noop2(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void dd_offer(struct wl_client *c, struct wl_resource *r, const char *m) {(void)c;(void)r;(void)m;}
static void dd_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a) {(void)c;(void)r;(void)a;}
static void dd_start_drag(struct wl_client *c, struct wl_resource *r,
                          struct wl_resource *src, struct wl_resource *origin,
                          struct wl_resource *icon, uint32_t serial)
{ (void)c;(void)r;(void)src;(void)origin;(void)icon;(void)serial; }
static void dd_set_selection(struct wl_client *c, struct wl_resource *r,
                             struct wl_resource *src, uint32_t serial)
{ (void)c;(void)r;(void)src;(void)serial; }

static const struct wl_data_source_interface data_source_impl = {
    .offer = dd_offer, .destroy = dd_noop2, .set_actions = dd_set_actions,
};
static const struct wl_data_device_interface data_device_impl = {
    .start_drag = dd_start_drag, .set_selection = dd_set_selection, .release = dd_noop2,
};
static void ddmgr_create_data_source(struct wl_client *client,
                                     struct wl_resource *r, uint32_t id)
{
    struct wl_resource *ds = wl_resource_create(client, &wl_data_source_interface, 3, id);
    if (!ds) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(ds, &data_source_impl, NULL, NULL);
}
static void ddmgr_get_data_device(struct wl_client *client,
                                  struct wl_resource *r, uint32_t id,
                                  struct wl_resource *seat)
{
    (void)seat;
    struct wl_resource *dd = wl_resource_create(client, &wl_data_device_interface, 3, id);
    if (!dd) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(dd, &data_device_impl, NULL, NULL);
}
static const struct wl_data_device_manager_interface ddmgr_impl = {
    .create_data_source = ddmgr_create_data_source,
    .get_data_device = ddmgr_get_data_device,
};
static void bind_data_device_manager(struct wl_client *client, void *data,
                                     uint32_t ver, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_data_device_manager_interface,
                                                ver > 3 ? 3 : ver, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &ddmgr_impl, NULL, NULL);
}

static void bind_seat(struct wl_client *client,void *data,uint32_t ver,uint32_t id)
{
    (void)ver;
    struct wl_resource *r=wl_resource_create(client,&wl_seat_interface,5,id);
    wl_resource_set_implementation(r,&seat_impl,data,NULL);
    wl_seat_send_capabilities(r,WL_SEAT_CAPABILITY_POINTER|WL_SEAT_CAPABILITY_TOUCH|WL_SEAT_CAPABILITY_KEYBOARD);
}
static void bind_output(struct wl_client *client,void *data,uint32_t ver,uint32_t id)
{
    (void)ver;
    ld_wl_t *wl=(ld_wl_t*)data;
    struct wl_resource *r=wl_resource_create(client,&wl_output_interface,2,id);
    wl_resource_set_implementation(r,&output_impl,wl,NULL);
    wl_output_send_geometry(r,0,0,96,96,WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "lite","lite-desktop",WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r,WL_OUTPUT_MODE_CURRENT|WL_OUTPUT_MODE_PREFERRED,
                        wl->width,wl->height,60000);
    wl_output_send_done(r);
}
static void bind_xdg_wm(struct wl_client *client,void *data,uint32_t ver,uint32_t id)
{
    (void)data;(void)ver;
    struct wl_resource *r=wl_resource_create(client,&xdg_wm_base_interface,7,id);
    wl_resource_set_implementation(r,&xdg_wm_base_impl,NULL,NULL);
    xdg_wm_base_send_ping(r,1);
}

/* ================================================================
 * 软件合成：把 ARGB8888/XRGB8888 buffer blit 到 ld_fb
 * ================================================================ */
/* 计算 surface 在 framebuffer 上的绝对坐标。subsurface 相对父 surface 定位，
 * 可嵌套；普通顶层 surface 直接用自身的 x/y。 */
static void surface_abs_pos(ld_wl_surface_t *s, int *out_x, int *out_y, int depth)
{
    /* 顶层 surface 的 x/y 是绝对坐标；subsurface 的绝对位置 = 父的绝对位置
     * + 自身相对父的偏移。递归求父位置，支持嵌套。 */
    if (!s->is_subsurface || !s->sub_parent || depth > 16) {
        *out_x = s->x; *out_y = s->y;
        return;
    }
    int px = 0, py = 0;
    surface_abs_pos(s->sub_parent, &px, &py, depth + 1);
    *out_x = px + s->sub_x;
    *out_y = py + s->sub_y;
}

static void blit_surface(ld_fb_t *fb, ld_wl_surface_t *s, int base_x, int base_y)
{
    if (!s->pixels || s->buf_w <= 0 || s->buf_h <= 0 || s->stride <= 0) return;
    const uint8_t *src = (const uint8_t *)s->pixels;
    int sw = s->buf_w, sh = s->buf_h, ss = s->stride;
    bool opaque = (s->format == WL_SHM_FORMAT_XRGB8888);

    for (int y = 0; y < sh; y++) {
        int fy = base_y + y;
        if (fy < 0 || fy >= (int)fb->height) continue;
        const uint8_t *srow = src + (size_t)y * ss;
        uint8_t *drow = fb->pixels + (size_t)fy * fb->stride;
        for (int x = 0; x < sw; x++) {
            int fx = base_x + x;
            if (fx < 0 || fx >= (int)fb->width) continue;
            uint8_t B = srow[x*4+0], G = srow[x*4+1], R = srow[x*4+2];
            uint8_t A = opaque ? 0xff : srow[x*4+3];
            uint8_t *d = drow + (size_t)fx * 4;
            if (A == 0xff) {
                d[0]=B; d[1]=G; d[2]=R; d[3]=0xff;
            } else if (A) {
                d[0]=(uint8_t)((B*A + d[0]*(255-A))/255);
                d[1]=(uint8_t)((G*A + d[1]*(255-A))/255);
                d[2]=(uint8_t)((R*A + d[2]*(255-A))/255);
            }
        }
    }
}

/* ================================================================
 * 对外 API
 * ================================================================ */
ld_wl_t *ld_wl_create(int width, int height, const char *socket_name)
{
    ld_wl_t *wl = calloc(1, sizeof(*wl));
    if (!wl) return NULL;
    wl->width = width; wl->height = height; wl->touch_id = -1;

    wl->display = wl_display_create();
    if (!wl->display) { free(wl); return NULL; }

    const char *name = NULL;
    if (socket_name && socket_name[0]) {
        /* wl_display_add_socket 返回 0 成功 / -1 失败，名字就是传入的 name */
        if (wl_display_add_socket(wl->display, socket_name) == 0)
            name = socket_name;
    } else {
        name = wl_display_add_socket_auto(wl->display); /* 返回 "wayland-N" */
    }
    if (!name) { wl_display_destroy(wl->display); free(wl); return NULL; }
    snprintf(wl->socket_name, sizeof(wl->socket_name), "%s", name);

    wl_global_create(wl->display, &wl_compositor_interface, 5, wl, bind_compositor);
    wl_global_create(wl->display, &wl_subcompositor_interface, 1, wl, bind_subcompositor);
    wl_global_create(wl->display, &wl_shm_interface, 1, wl, bind_shm);
    wl_global_create(wl->display, &wl_data_device_manager_interface, 3, wl, bind_data_device_manager);
    wl_global_create(wl->display, &wl_seat_interface, 5, wl, bind_seat);
    wl_global_create(wl->display, &wl_output_interface, 2, wl, bind_output);
    wl_global_create(wl->display, &xdg_wm_base_interface, 7, wl, bind_xdg_wm);

    return wl;
}

void ld_wl_destroy(ld_wl_t *wl)
{
    if (!wl) return;
    if (wl->display) wl_display_destroy(wl->display);
    free(wl);
}

const char *ld_wl_socket_name(ld_wl_t *wl) { return wl ? wl->socket_name : NULL; }

void ld_wl_dispatch(ld_wl_t *wl, int timeout_ms)
{
    if (!wl || !wl->display) return;
    wl_event_loop_dispatch(wl_display_get_event_loop(wl->display), timeout_ms);
    wl_display_flush_clients(wl->display);
}

/* 闪烁诊断：累计"surface 标记 mapped 却没有有效像素"的合成帧数。
 * 真机终端若反复处于该状态，blit 会跳过它 → 该帧窗口消失 → 闪烁。
 * 计数增长说明是 buffer/像素生命周期问题；计数为 0 说明闪烁在 dmabuf 提交层。 */
unsigned long g_ld_empty_frames = 0;
unsigned long g_ld_composite_frames = 0;

int ld_wl_composite(ld_wl_t *wl, ld_fb_t *fb)
{
    if (!wl) return 0;
    int n = 0;
    g_ld_composite_frames++;
    for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next) {
        if (s->destroyed || !s->mapped || s->is_cursor) continue;
        if (!s->pixels || s->buf_w <= 0 || s->buf_h <= 0 || s->stride <= 0)
            g_ld_empty_frames++;  /* 本应显示却无像素：这一帧会闪 */
        int ax, ay;
        surface_abs_pos(s, &ax, &ay, 0);
        blit_surface(fb, s, ax, ay);
        n++;
    }
    return n;
}

void ld_wl_send_frames(ld_wl_t *wl)
{
    if (!wl) return;
    for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next) {
        ld_frame_cb_t *cb = s->callbacks;
        s->callbacks = NULL;
        while (cb) {
            ld_frame_cb_t *next = cb->next;
            wl_callback_send_done(cb->res, next_serial(wl));
            wl_resource_destroy(cb->res);
            free(cb);
            cb = next;
        }
        /* 合成已完成，当前 buffer 的像素已被 blit 到 fb，可以归还客户端复用。
         * 缺这一步 GTK/Qt 会认为 buffer 一直被占用 → 反复 destroy+create →
         * 触发 surface 反复 unmapped/mapped → 整屏闪烁。released 标志幂等。 */
        if (!s->destroyed && s->mapped && s->buffer_meta)
            buffer_release((buf_meta_t *)s->buffer_meta);
    }
    wl_display_flush_clients(wl->display);
}

static ld_wl_surface_t *hit_test(ld_wl_t *wl, float x, float y)
{
    ld_wl_surface_t *hit = NULL;
    for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next) {
        /* 光标 surface 与子表面都不参与命中：光标由系统处理，子表面点击穿透到
         * 父窗口（Firefox 的滚动条/视频叠层点击要落到父窗口的 GTK 事件处理）。 */
        if (s->destroyed || !s->mapped || s->is_cursor || s->is_subsurface || s->buf_w <= 0)
            continue;
        int ax, ay;
        surface_abs_pos(s, &ax, &ay, 0);
        if (x >= ax && x < ax + s->buf_w && y >= ay && y < ay + s->buf_h)
            hit = s; /* 取最上层命中 */
    }
    return hit;
}

bool ld_wl_pointer(ld_wl_t *wl, int action, float x, float y)
{
    if (!wl) return false;
    ld_wl_record_diag(wl, x, y, action);
    ld_wl_surface_t *s = hit_test(wl, x, y);

    /* 目标 surface 所属客户端的 pointer resource。多客户端下绝不能用全局单例，
     * 否则 enter/motion/button 发到别的客户端 → 事件被丢或被杀。 */
    struct wl_resource *pr = NULL;
    ld_client_input_t *ci = NULL;
    if (s) {
        ci = find_client_input(wl, wl_resource_get_client(s->resource));
        if (ci) pr = ci->pointer_res;
    } else if (wl->pointer_focus) {
        /* 离开窗口也要用旧焦点所属客户端的 resource 发 leave */
        ci = find_client_input(wl, wl_resource_get_client(wl->pointer_focus->resource));
        if (ci) pr = ci->pointer_res;
    }
    if (!pr) pr = wl->pointer_res; /* 兜底（单客户端兼容） */

    /* 命中窗口即设为键盘焦点（终端要点一下才能打字）。
     * 关键：必须在任何提前 return 之前完成。旧代码把它放在 pr 检查之后，
     * 一旦 pointer resource 拿不到就提前 return false，焦点永远切不到终端，
     * 键盘事件发不进 VTE —— 这正是"点终端没反应 + 输入不进终端"的根因之一。 */
    if (s && action == 0) wl->focused = s;

    /* 拿不到 pointer resource 时：若已命中窗口，仍返回 true 消费事件，
     * 绝不能 return false 让事件落到桌面（"点终端=点桌面"的直接原因）。 */
    if (!pr) return s ? true : false;

    /* 焦点切换：GTK 只有在 pointer enter 之后才认为指针落在自己 surface 上，
     * 否则后续 motion/button 会被忽略。命中变化时必须 leave 旧的、enter 新的。 */
    if (s != wl->pointer_focus) {
        if (wl->pointer_focus) {
            ld_client_input_t *oldci =
                find_client_input(wl, wl_resource_get_client(wl->pointer_focus->resource));
            struct wl_resource *oldpr = (oldci && oldci->pointer_res) ? oldci->pointer_res : pr;
            wl_pointer_send_leave(oldpr, next_serial(wl), wl->pointer_focus->resource);
        }
        if (s) {
            wl_fixed_t ex = wl_fixed_from_double((double)(x - s->x));
            wl_fixed_t ey = wl_fixed_from_double((double)(y - s->y));
            wl_pointer_send_enter(pr, next_serial(wl), s->resource, ex, ey);
        }
        wl->pointer_focus = s;
        wl_pointer_send_frame(pr);
    }

    if (!s) return false; /* 桌面空白处：交给 shell */

    wl_fixed_t lx = wl_fixed_from_double((double)(x - s->x));
    wl_fixed_t ly = wl_fixed_from_double((double)(y - s->y));

    if (action < 0) {
        /* 移动/悬停 */
        wl_pointer_send_motion(pr, 0, lx, ly);
    } else {
        /* 按键：Android 的 button 事件不带坐标，先把位置同步到当前点，
         * GTK 会用最后一次 motion 的坐标作为点击落点。 */
        wl_pointer_send_motion(pr, 0, lx, ly);
        wl_pointer_send_button(pr, next_serial(wl), 0, 0x110,
            action == 0 ? WL_POINTER_BUTTON_STATE_PRESSED
                        : WL_POINTER_BUTTON_STATE_RELEASED);
    }
    wl_pointer_send_frame(pr);
    wl_display_flush_clients(wl->display);
    return true;
}

/* 内部：发一个带 modifiers 的按键。mods 是 depressed 位掩码（bit0=Shift）。 */
static bool key_with_mods(ld_wl_t *wl, int action, int evdev_code, uint32_t mods)
{
    if (!wl || evdev_code < 0 || evdev_code > 255) return false;
    ld_wl_surface_t *s = wl->focused;
    if (!s || s->destroyed || !s->mapped) return false;

    /* 必须用焦点 surface 所属客户端的 keyboard resource，多客户端下不串台 */
    ld_client_input_t *ci = find_client_input(wl, wl_resource_get_client(s->resource));
    struct wl_resource *kr = (ci && ci->keyboard_res) ? ci->keyboard_res : wl->keyboard_res;
    if (!kr) return false;

    /* 键盘焦点变化时必须先 enter，客户端才会接受 key 事件。
     * 若旧焦点属于别的客户端，要先用它的 keyboard resource 发 leave。 */
    if (wl->kb_focus_surf != s->resource) {
        if (wl->kb_focus_surf) {
            ld_wl_surface_t * olds = NULL;
            for (ld_wl_surface_t *it = wl->surfaces; it; it = it->next)
                if (it->resource == wl->kb_focus_surf) { olds = it; break; }
            struct wl_resource *oldkr = kr;
            if (olds) {
                ld_client_input_t *oci = find_client_input(wl, wl_resource_get_client(olds->resource));
                if (oci && oci->keyboard_res) oldkr = oci->keyboard_res;
            }
            wl_keyboard_send_leave(oldkr, next_serial(wl), wl->kb_focus_surf);
        }
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(kr, next_serial(wl), s->resource, &keys);
        wl_array_release(&keys);
        wl->kb_focus_surf = s->resource;
    }
    /* 先同步 modifiers，再发 key（GTK/VTE 用 modifiers+keycode 解析字符） */
    wl_keyboard_send_modifiers(kr, next_serial(wl), mods, 0, 0, 0);
    /* 发 raw evdev 码：GDK3 客户端会自己 +8 转成 XKB keycode 查 keymap。
     * 若这里再 +8 会变成 evdev+16，导致按键整体偏移 8（backspace→u）。 */
    wl_keyboard_send_key(kr, next_serial(wl), 0,
                         (uint32_t)evdev_code,
                         action == 0 ? WL_KEYBOARD_KEY_STATE_PRESSED
                                     : WL_KEYBOARD_KEY_STATE_RELEASED);
    wl_display_flush_clients(wl->display);
    return true;
}

/* ================================================================
 * 真机诊断快照：把命中链路关键状态写成两行文本，画在屏幕左下角。
 * 用于定位"点终端却落到桌面"这类只在真机 GTK 生命周期下出现的问题。
 * ================================================================ */
static char g_diag0[256];
static char g_diag1[512];

void ld_wl_record_diag(ld_wl_t *wl, float x, float y, int action)
{
    if (!wl) return;
    ld_wl_surface_t *hit = hit_test(wl, x, y);
    int n = 0;
    for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next) if (!s->destroyed) n++;

    const char *hitname = hit ? (hit->title[0] ? hit->title : hit->app_id) : "(none)";
    int hit_pr = 0, hit_kr = 0;
    if (hit) {
        ld_client_input_t *ci = find_client_input(wl, wl_resource_get_client(hit->resource));
        hit_pr = (ci && ci->pointer_res) ? 1 : 0;
        hit_kr = (ci && ci->keyboard_res) ? 1 : 0;
    }
    snprintf(g_diag0, sizeof(g_diag0),
             "IN a=%d (%.0f,%.0f) hit=%s map=%d buf=%dx%d pr=%d kr=%d nS=%d",
             action, x, y, hitname,
             hit ? (hit->mapped ? 1 : 0) : -1,
             hit ? hit->buf_w : -1, hit ? hit->buf_h : -1,
             hit_pr, hit_kr, n);

    size_t off = 0;
    off += (size_t)snprintf(g_diag1 + off, sizeof(g_diag1) - off, "W:");
    for (ld_wl_surface_t *s = wl->surfaces; s && off < sizeof(g_diag1) - 80; s = s->next) {
        if (s->destroyed) continue;
        const char *nm = s->title[0] ? s->title : s->app_id;
        if (!nm[0]) nm = "?";
        off += (size_t)snprintf(g_diag1 + off, sizeof(g_diag1) - off,
                 " [%s @%d,%d %dx%d m%d f%d]",
                 nm, s->x, s->y, s->buf_w, s->buf_h,
                 s->mapped ? 1 : 0, (wl->focused == s) ? 1 : 0);
    }
    off += (size_t)snprintf(g_diag1 + off, sizeof(g_diag1) - off,
             " | pf=%s EF=%lu/%lu", wl->pointer_focus ? "yes" : "no",
             g_ld_empty_frames, g_ld_composite_frames);
}

const char *ld_wl_diag_line(int line)
{
    return line == 0 ? g_diag0 : g_diag1;
}

bool ld_wl_key(ld_wl_t *wl, int action, int evdev_code)
{
    return key_with_mods(wl, action, evdev_code, 0);
}

/* ASCII 字符 → (evdev keycode, shift) 。标准 Linux evdev + US keymap。
 * 返回 false 表示该字符无法用按键表达（非 ASCII/控制字符另处理）。 */
static bool ascii_to_key(unsigned char c, int *evdev, bool *shift)
{
    *shift = false;
    /* 字母的 evdev 码不是按字母序排列，必须与 Android WdKeyInput.kt 的
     * keyCodeToEvdev 表逐项一致（标准 Linux input-event-codes.h）。 */
    switch (c) {
    case 'a': case 'A': *evdev = 30; break;
    case 'b': case 'B': *evdev = 48; break;
    case 'c': case 'C': *evdev = 46; break;
    case 'd': case 'D': *evdev = 32; break;
    case 'e': case 'E': *evdev = 18; break;
    case 'f': case 'F': *evdev = 33; break;
    case 'g': case 'G': *evdev = 34; break;
    case 'h': case 'H': *evdev = 35; break;
    case 'i': case 'I': *evdev = 23; break;
    case 'j': case 'J': *evdev = 36; break;
    case 'k': case 'K': *evdev = 37; break;
    case 'l': case 'L': *evdev = 38; break;
    case 'm': case 'M': *evdev = 50; break;
    case 'n': case 'N': *evdev = 49; break;
    case 'o': case 'O': *evdev = 24; break;
    case 'p': case 'P': *evdev = 25; break;
    case 'q': case 'Q': *evdev = 16; break;
    case 'r': case 'R': *evdev = 19; break;
    case 's': case 'S': *evdev = 31; break;
    case 't': case 'T': *evdev = 20; break;
    case 'u': case 'U': *evdev = 22; break;
    case 'v': case 'V': *evdev = 47; break;
    case 'w': case 'W': *evdev = 17; break;
    case 'x': case 'X': *evdev = 45; break;
    case 'y': case 'Y': *evdev = 21; break;
    case 'z': case 'Z': *evdev = 44; break;
    default: break;
    }
    if (*evdev) { if (c >= 'A' && c <= 'Z') *shift = true; return true; }
    if (c >= '1' && c <= '9') { *evdev = 2 + (c - '1'); return true; }
    switch (c) {
    case '0': *evdev = 11; return true;
    case ' ': *evdev = 57; return true;
    case '\n': case '\r': *evdev = 28; return true;   /* KEY_ENTER */
    case '\b': *evdev = 14; return true;              /* KEY_BACKSPACE */
    case '\t': *evdev = 15; return true;              /* KEY_TAB */
    case '-': *evdev = 12; return true;
    case '_': *evdev = 12; *shift = true; return true;
    case '=': *evdev = 13; return true;
    case '+': *evdev = 13; *shift = true; return true;
    case '[': *evdev = 26; return true;
    case ']': *evdev = 27; return true;
    case '{': *evdev = 26; *shift = true; return true;
    case '}': *evdev = 27; *shift = true; return true;
    case '\\': *evdev = 43; return true;
    case '|': *evdev = 43; *shift = true; return true;
    case ';': *evdev = 39; return true;
    case ':': *evdev = 39; *shift = true; return true;
    case '\'': *evdev = 40; return true;
    case '"': *evdev = 40; *shift = true; return true;
    case '`': *evdev = 41; return true;
    case '~': *evdev = 41; *shift = true; return true;
    case ',': *evdev = 51; return true;
    case '.': *evdev = 52; return true;
    case '/': *evdev = 53; return true;
    case '<': *evdev = 51; *shift = true; return true;
    case '>': *evdev = 52; *shift = true; return true;
    case '?': *evdev = 53; *shift = true; return true;
    case '!': *evdev = 2;  *shift = true; return true;
    case '@': *evdev = 3;  *shift = true; return true;
    case '#': *evdev = 4;  *shift = true; return true;
    case '$': *evdev = 5;  *shift = true; return true;
    case '%': *evdev = 6;  *shift = true; return true;
    case '^': *evdev = 7;  *shift = true; return true;
    case '&': *evdev = 8;  *shift = true; return true;
    case '*': *evdev = 9;  *shift = true; return true;
    case '(': *evdev = 10; *shift = true; return true;
    case ')': *evdev = 11; *shift = true; return true;
    default: return false;
    }
}

void ld_wl_text(ld_wl_t *wl, const char *utf8, size_t len)
{
    if (!wl || !utf8) return;
    const uint32_t SHIFT_MOD = 1u; /* modifier bit0 = Shift */
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)utf8[i];
        int evdev = 0; bool shift = false;
        if (!ascii_to_key(c, &evdev, &shift)) continue; /* 非 ASCII 跳过 */
        if (shift) {
            /* Shift 按下（LEFTSHIFT evdev=42）+ modifier 生效 */
            key_with_mods(wl, 0, 42, SHIFT_MOD);
        }
        key_with_mods(wl, 0, evdev, shift ? SHIFT_MOD : 0);
        key_with_mods(wl, 1, evdev, shift ? SHIFT_MOD : 0);
        if (shift) {
            key_with_mods(wl, 1, 42, 0);
        }
    }
}

bool ld_wl_touch(ld_wl_t *wl, int action, float x, float y)
{
    if (!wl) return false;
    ld_wl_surface_t *s = hit_test(wl, x, y);
    if (action == 0) { /* DOWN：更新焦点 */
        if (s) { wl->focused = s; wl->pointer_focus = s; }
    }
    if (!s) return false;

    uint32_t serial = next_serial(wl);
    wl_fixed_t lx = wl_fixed_from_double((double)(x - s->x));
    wl_fixed_t ly = wl_fixed_from_double((double)(y - s->y));

    /* 取目标 surface 所属客户端的 device resource，避免多客户端串台 */
    ld_client_input_t *ci = find_client_input(wl, wl_resource_get_client(s->resource));
    struct wl_resource *tr = (ci && ci->touch_res) ? ci->touch_res : wl->touch_res;
    struct wl_resource *pr = (ci && ci->pointer_res) ? ci->pointer_res : wl->pointer_res;

    if (tr) {
        if (action == 0) {
            wl_touch_send_down(tr, serial, 0, s->resource, 0, lx, ly);
            wl_touch_send_frame(tr);
        } else if (action == 2) {
            wl_touch_send_motion(tr, 0, 0, lx, ly);
            wl_touch_send_frame(tr);
        } else if (action == 1) {
            wl_touch_send_up(tr, next_serial(wl), 0, 0);
            wl_touch_send_frame(tr);
        }
    } else if (pr) {
        if (action == 0 || action == 2)
            wl_pointer_send_motion(pr, 0, lx, ly);
        if (action == 0)
            wl_pointer_send_button(pr, next_serial(wl), 0, 0x110, WL_POINTER_BUTTON_STATE_PRESSED);
        if (action == 1)
            wl_pointer_send_button(pr, next_serial(wl), 0, 0x110, WL_POINTER_BUTTON_STATE_RELEASED);
    }
    wl_display_flush_clients(wl->display);
    return true;
}

bool ld_wl_has_windows(ld_wl_t *wl)
{
    if (!wl) return false;
    for (ld_wl_surface_t *s = wl->surfaces; s; s = s->next)
        if (!s->destroyed && s->mapped) return true;
    return false;
}
