/* ld_wayland.h - 内嵌 Wayland compositor。
 *
 * lite-desktop 不只是"静态卡片"：它是真正的最小 Wayland 合成器，
 * 复用软件光栅化 (ld_fb) 把客户端 surface 合成到 WD dmabuf。
 * 原生 Wayland 客户端 (GTK/Qt/SDL/简单 C) 设 WAYLAND_DISPLAY 指向
 * 本合成器 socket，即可开窗、收 configure、提交 shm buffer 出画。
 *
 * 依赖：libwayland-server（官方 rootfs 自带 1.22.0），无 wlroots、无 X11、
 * 无 GBM/EGL，全部 CPU 合成，契合"占用少 + 移动优化"。
 */
#ifndef LD_WAYLAND_H
#define LD_WAYLAND_H

#include <stdbool.h>
#include <stdint.h>
#include "ld_gfx.h"

struct wl_display;
struct wl_resource;
struct ld_wl;

typedef struct ld_frame_cb {
    struct wl_resource *res;
    struct ld_frame_cb *next;
} ld_frame_cb_t;

/* 一个已提交的 Wayland surface（窗口内容） */
typedef struct ld_wl_surface {
    struct wl_resource *resource;      /* wl_surface 资源 */
    struct ld_wl *owner;               /* 所属 compositor */

    void  *attached_meta;              /* attach 但尚未 commit 的 buffer meta */
    void  *buffer_meta;                /* 已 commit 的 buffer meta（借用指针） */

    const void *pixels;                /* 当前显示像素（指向 self->frame 私有副本） */
    /* 私有像素副本：commit 时从 wl_shm buffer 拷入。这样 surface 的显示与命中
     * 完全不依赖客户端 wl_buffer 的生命周期——GTK/Qt 每帧销毁重建 buffer 时，
     * 窗口仍能持续显示、持续可点击，不会闪也不会被桌面吞掉点击。 */
    uint8_t *frame;                    /* 私有像素缓冲（stride*height 字节） */
    size_t   frame_cap;                /* frame 已分配容量 */
    int    buf_w, buf_h;               /* buffer 像素尺寸 */
    int    stride;                     /* 每行字节数 */
    uint32_t format;                   /* WL_SHM_FORMAT_* */

    int    x, y;                       /* 合成到 framebuffer 的位置 */
    int    win_w, win_h;               /* xdg_toplevel configure 的期望尺寸 */
    bool   mapped;                     /* 已 commit 且 attach 了 buffer */
    bool   destroyed;
    bool   is_cursor;                  /* wl_pointer.set_cursor 指定的光标 surface：
                                        * 不参与合成显示，也不参与命中/焦点。GTK 会在
                                        * commit 光标图片后把它当普通 surface 混进来，
                                        * 若不标记会在屏幕上显示成鼠标指针并吞掉点击。 */

    /* wl_subsurface:Firefox/GTK 用子表面做滚动条、视频叠层、弹出层。
     * 子表面跟随父 surface 定位，不进主命中链表。 */
    bool   is_subsurface;
    struct ld_wl_surface *sub_parent;
    int    sub_x, sub_y;               /* 相对父 surface 的偏移 */

    struct wl_resource *xdg_surface_res;
    struct wl_resource *xdg_toplevel_res;
    uint32_t pending_configure_serial;
    bool     configure_acked;
    char     title[128];
    char     app_id[128];

    ld_frame_cb_t *callbacks;          /* 待触发的 frame callback 链表 */

    struct ld_wl_surface *next;
} ld_wl_surface_t;

/* 每客户端一套 seat 设备 resource 的结构定义在 .c 内部（含 wl_listener，
 * 避免本头文件依赖 wayland-server）。ld_wl_t 里以 void* 持有链表头。 */
struct ld_client_input;

typedef struct ld_wl {
    struct wl_display *display;
    char   socket_name[64];
    int    width, height;
    uint32_t serial;

    ld_wl_surface_t *surfaces;         /* 栈序：表尾为最上层 */
    ld_wl_surface_t *focused;

    struct wl_resource *seat_res;
    void  *inputs;                     /* ld_client_input_t* 链表头（每客户端一套设备） */
    /* 兼容旧代码读取：指向最近一次绑定；事件发送一律走 inputs */
    struct wl_resource *pointer_res;
    struct wl_resource *keyboard_res;
    struct wl_resource *touch_res;
    ld_wl_surface_t *pointer_focus;
    struct wl_resource *kb_focus_surf; /* 上次 keyboard enter 面向的 surface */
    int  touch_id;
} ld_wl_t;

/* 创建 compositor 并监听 socket。socket_name 为 NULL 时自动选择 wayland-N。 */
ld_wl_t *ld_wl_create(int width, int height, const char *socket_name);
void     ld_wl_destroy(ld_wl_t *wl);

/* 实际监听的 socket 名称（用于设置 WAYLAND_DISPLAY） */
const char *ld_wl_socket_name(ld_wl_t *wl);

/* 非阻塞派发一次客户端请求（WD 事件循环每帧调用）。timeout_ms=0 只处理排队请求。 */
void ld_wl_dispatch(ld_wl_t *wl, int timeout_ms);

/* 把所有已 map 的 surface 按栈序合成到 fb（调用方已 clear 背景）。返回绘制数量。 */
int ld_wl_composite(ld_wl_t *wl, ld_fb_t *fb);

/* 合成完成后给客户端发送 frame callback，驱动下一帧。 */
void ld_wl_send_frames(ld_wl_t *wl);

/* 把屏幕坐标触摸转发给命中窗口。action: 0=DOWN 1=UP 2=MOVE。 */
bool ld_wl_touch(ld_wl_t *wl, int action, float x, float y);

/* 把"鼠标指针"事件转发给命中窗口（LinuxHub 的 WD 链把手指滑动转成指针）。
 * action: <0=移动/悬停, 0=左键按下, 1=左键抬起；x/y 为屏幕绝对像素坐标。
 * 会维护 pointer focus，正确发 enter/leave，GTK 应用才会响应点击。
 * 返回 true 表示被某个 Wayland 窗口消费。 */
bool ld_wl_pointer(ld_wl_t *wl, int action, float x, float y);

/* 把按键事件转发给当前键盘焦点窗口。action: 0=按下 1=抬起；
 * keycode 是 Linux evdev 码（原生值，函数内部 +8 转 XKB keycode）。 */
bool ld_wl_key(ld_wl_t *wl, int action, int evdev_code);

/* 把一段 UTF-8 文本发给当前键盘焦点窗口。软键盘（Gboard/系统输入法）打出的
 * 普通字符走 INPUT_TYPE_TEXT_INPUT 通道，不是逐键的 INPUT_TYPE_KEY；这里把
 * ASCII 字符按 US keymap 转成按键序列（含 Shift），换行/退格/Tab 特殊处理，
 * 让终端能真正收到命令。非 ASCII 字符跳过（终端命令以 ASCII 为主）。 */
void ld_wl_text(ld_wl_t *wl, const char *utf8, size_t len);

/* 是否有已映射客户端窗口 */
bool ld_wl_has_windows(ld_wl_t *wl);

/* 真机诊断：记录一次指针事件的命中链路（在 ld_wl_pointer 内部也会自动调用）。 */
void ld_wl_record_diag(ld_wl_t *wl, float x, float y, int action);

/* 真机诊断：返回最近一次指针事件的命中链路快照（两行文本），供合成器画在屏幕上。
 * line=0：指针坐标 / 命中 surface / mapped / 是否有 pointer+keyboard resource / surface 数
 * line=1：每个 surface 的几何(x,y,w,h,mapped) 与当前 pointer/keyboard 焦点 */
const char *ld_wl_diag_line(int line);

#endif
