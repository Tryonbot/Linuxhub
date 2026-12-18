/* ld_shell.h - 极简移动桌面外壳：窗口栈、命中测试、绘制。
 * 这是一个"合成器 + shell"的最小实现：自己管理一组矩形窗口，
 * 软件合成到 WD dmabuf。窗口内容目前是示例卡片，后续可接入应用协议。 */
#ifndef LD_SHELL_H
#define LD_SHELL_H

#include "ld_gfx.h"
#include <stdbool.h>
#include <stdint.h>

#define LD_MAX_WINDOWS 8

typedef struct {
    int x, y, w, h;
    ld_color_t accent;
    char title[24];
    char body[48];
    bool visible;
    bool focused;
} ld_window_t;

struct ld_apps_t; /* 前向声明，避免头文件循环依赖 */

typedef struct {
    ld_window_t wins[LD_MAX_WINDOWS];
    int count;
    int focus_idx;      /* -1 表示无焦点 */
    int dragging;       /* 正在拖动的窗口索引，-1 无 */
    int drag_offx, drag_offy;

    /* dock 应用启动器：由 main 注入，dock 图标显示应用标签，点击触发回调 */
    const struct ld_apps_t *apps;
    void (*on_launch)(int index, void *userdata);
    void *launch_userdata;
    int dock_click_index; /* 最近一次 dock 点击的应用索引，-1 表示无 */
} ld_shell_t;

void ld_shell_init(ld_shell_t *sh, int fb_w, int fb_h);
void ld_shell_set_apps(ld_shell_t *sh, const struct ld_apps_t *apps,
                       void (*on_launch)(int index, void *userdata), void *userdata);
void ld_shell_draw(ld_shell_t *sh, ld_fb_t *fb, int fps, int frames);

/* 触摸事件：type 用 protocol.h 的 INPUT_ACTION_*；坐标是屏幕像素。
 * 返回 true 表示事件被消费。 */
bool ld_shell_touch(ld_shell_t *sh, int action, float x, float y, int fb_w, int fb_h);

#endif
