/* ld_shell.c - 极简移动桌面 shell 实现。 */
#include "ld_shell.h"
#include "ld_apps.h"
#include <string.h>
#include <stdio.h>

/* 顶部状态栏 / 底部 dock 高度 */
#define TOPBAR_H 44
#define DOCK_H   72

static void add_win(ld_shell_t *sh, int x, int y, int w, int h,
                    ld_color_t accent, const char *title, const char *body)
{
    if (sh->count >= LD_MAX_WINDOWS) return;
    ld_window_t *wnd = &sh->wins[sh->count++];
    wnd->x = x; wnd->y = y; wnd->w = w; wnd->h = h;
    wnd->accent = accent;
    wnd->visible = true;
    wnd->focused = false;
    snprintf(wnd->title, sizeof(wnd->title), "%s", title);
    snprintf(wnd->body, sizeof(wnd->body), "%s", body);
}

void ld_shell_init(ld_shell_t *sh, int fb_w, int fb_h)
{
    (void)fb_h;
    memset(sh, 0, sizeof(*sh));
    sh->focus_idx = -1;
    sh->dragging = -1;
    sh->dock_click_index = -1;
    sh->apps = NULL;
    sh->on_launch = NULL;
    sh->launch_userdata = NULL;

    /* 依据屏幕宽度自适应布局：窄屏单列，宽屏两列 */
    int margin = fb_w * 4 / 100;
    if (margin < 16) margin = 16;
    int avail = fb_w - 2 * margin;
    int card_w = (avail > 700) ? (avail - margin) / 2 : avail;
    int card_h = 150;
    int start_y = TOPBAR_H + margin;

    add_win(sh, margin, start_y, card_w, card_h, LD_ACCENT,
            "SYSTEM", "LINUXHUB LITE DESKTOP");
    add_win(sh, margin + (card_w + margin) * ((avail > 700) ? 1 : 0),
            start_y + (avail > 700 ? 0 : (card_h + margin)),
            card_w, card_h, (ld_color_t){0x2e,0x7d,0x5b,0xff},
            "TOUCH", "DRAG WINDOWS, TAP DOCK");
    if (avail > 700) {
        add_win(sh, margin, start_y + card_h + margin, card_w, card_h,
                (ld_color_t){0xb0,0x6b,0x2f,0xff}, "STATUS", "CPU / MEM / BATTERY");
        add_win(sh, margin + card_w + margin, start_y + card_h + margin,
                card_w, card_h, (ld_color_t){0x7a,0x4f,0xa8,0xff},
                "ABOUT", "BUILT ON DISPLAY PRODUCER");
    }
}

void ld_shell_set_apps(ld_shell_t *sh, const struct ld_apps_t *apps,
                       void (*on_launch)(int index, void *userdata), void *userdata)
{
    sh->apps = apps;
    sh->on_launch = on_launch;
    sh->launch_userdata = userdata;
}

static bool in_rect(float x, float y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x <= rx + rw && y >= ry && y <= ry + rh;
}

bool ld_shell_touch(ld_shell_t *sh, int action, float x, float y, int fb_w, int fb_h)
{
    (void)fb_h;
    if (action == 0) { /* DOWN */
        /* 逆序命中：最上层窗口优先 */
        for (int i = sh->count - 1; i >= 0; i--) {
            ld_window_t *w = &sh->wins[i];
            if (!w->visible) continue;
            if (in_rect(x, y, w->x, w->y, w->w, w->h)) {
                /* 点击标题栏区域开始拖动 */
                if (y <= w->y + 44) {
                    sh->dragging = i;
                    sh->drag_offx = (int)x - w->x;
                    sh->drag_offy = (int)y - w->y;
                }
                /* 置顶焦点 */
                sh->focus_idx = i;
                for (int j = 0; j < sh->count; j++) sh->wins[j].focused = (j == i);
                /* 把焦点窗口移动到绘制顺序最后（最上层） */
                ld_window_t tmp = sh->wins[i];
                for (int j = i; j < sh->count - 1; j++) sh->wins[j] = sh->wins[j + 1];
                sh->wins[sh->count - 1] = tmp;
                sh->focus_idx = sh->count - 1;
                if (sh->dragging == i) sh->dragging = sh->count - 1;
                return true;
            }
        }
        /* 点击 dock 图标：启动对应应用 */
        if (sh->apps && sh->apps->count > 0 && y >= fb_h - DOCK_H && y < fb_h) {
            int slots = sh->apps->count;
            int iw = fb_w / (slots + 1);
            for (int s = 0; s < slots; s++) {
                int cx = iw * (s + 1);
                if (in_rect(x, y, cx - iw/2, fb_h - DOCK_H, iw, DOCK_H)) {
                    sh->dock_click_index = s;
                    if (sh->on_launch) sh->on_launch(s, sh->launch_userdata);
                    return true;
                }
            }
        }
    } else if (action == 2) { /* MOVE */
        if (sh->dragging >= 0 && sh->dragging < sh->count) {
            ld_window_t *w = &sh->wins[sh->dragging];
            w->x = (int)x - sh->drag_offx;
            w->y = (int)y - sh->drag_offy;
            if (w->x < 0) w->x = 0;
            if (w->y < TOPBAR_H) w->y = TOPBAR_H;
            if (w->x + w->w > fb_w) w->x = fb_w - w->w;
            return true;
        }
    } else if (action == 1) { /* UP */
        if (sh->dragging >= 0) { sh->dragging = -1; return true; }
    }
    return false;
}

static void draw_topbar(ld_shell_t *sh, ld_fb_t *fb, int fps)
{
    (void)sh;
    ld_fill_rect(fb, 0, 0, fb->width, TOPBAR_H, LD_PANEL);
    ld_hline(fb, 0, TOPBAR_H - 1, fb->width, (ld_color_t){0x33,0x3d,0x4f,0xff});
    ld_draw_text(fb, 16, 14, "LITE DESKTOP", LD_TEXT, 2);
    char fpsbuf[24];
    snprintf(fpsbuf, sizeof(fpsbuf), "%dFPS", fps);
    int fw = ld_text_width(fpsbuf, 2);
    ld_draw_text(fb, fb->width - fw - 16, 14, fpsbuf, LD_ACCENT, 2);
}

static void draw_dock(ld_shell_t *sh, ld_fb_t *fb)
{
    int dy = fb->height - DOCK_H;
    ld_fill_rect_alpha(fb, 0, dy, fb->width, DOCK_H, (ld_color_t){0x0a,0x0d,0x14,0xff}, 220);
    ld_hline(fb, 0, dy, fb->width, (ld_color_t){0x2a,0x33,0x44,0xff});
    if (!sh->apps || sh->apps->count <= 0) return;
    int slots = sh->apps->count;
    int iw = fb->width / (slots + 1);
    for (int s = 0; s < slots; s++) {
        int cx = iw * (s + 1);
        int cy = dy + DOCK_H / 2;
        ld_color_t col = ld_apps_is_running(s) ? LD_ACCENT : LD_DIM;
        /* 圆角图标底板 */
        ld_fill_roundrect(fb, cx - 26, cy - 22, 52, 44, 10, col);
        /* 应用短标签（居中，scale=1 小字） */
        const char *label = sh->apps->apps[s].label;
        int tw = ld_text_width(label, 1);
        ld_draw_text(fb, cx - tw/2, cy - 4, label, (ld_color_t){0x0a,0x0d,0x14,0xff}, 1);
    }
}

void ld_shell_draw(ld_shell_t *sh, ld_fb_t *fb, int fps, int frames)
{
    (void)frames;
    ld_fb_clear(fb, LD_BG);

    /* 顶部状态栏 */
    draw_topbar(sh, fb, fps);

    /* 窗口（按数组顺序绘制，最后绘制的在最上层） */
    for (int i = 0; i < sh->count; i++) {
        ld_window_t *w = &sh->wins[i];
        if (!w->visible) continue;
        /* 阴影 */
        ld_fill_roundrect(fb, w->x + 4, w->y + 4, w->w, w->h, 12,
                          (ld_color_t){0x00,0x00,0x00,0xff});
        /* 卡片主体 */
        ld_fill_roundrect(fb, w->x, w->y, w->w, w->h, 12, LD_PANEL);
        /* 标题栏 */
        ld_color_t bar = w->focused ? w->accent : (ld_color_t){0x2a,0x31,0x40,0xff};
        ld_fill_roundrect(fb, w->x, w->y, w->w, 44, 12, bar);
        /* 标题栏下方补平（圆角只在上沿） */
        ld_fill_rect(fb, w->x, w->y + 32, w->w, 12, bar);
        ld_draw_text(fb, w->x + 14, w->y + 14, w->title, LD_TEXT, 2);
        /* 卡片内容 */
        ld_draw_text(fb, w->x + 14, w->y + 64, w->body, LD_DIM, 2);
        int line_w = w->w - 28;
        ld_fill_rect(fb, w->x + 14, w->y + 100, line_w, 2,
                     (ld_color_t){0x33,0x3d,0x4d,0xff});
        ld_fill_rect(fb, w->x + 14, w->y + 112, line_w * 2 / 3, 2,
                     (ld_color_t){0x33,0x3d,0x4d,0xff});
    }

    /* 底部 dock */
    draw_dock(sh, fb);
}
