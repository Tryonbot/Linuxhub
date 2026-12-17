/* ld_gfx.h - 轻量软件光栅化：仅依赖线性 ABGR8888 的 mmap framebuffer。
 * 不依赖 GPU / EGL / GBM，适配 Anland 呈现链提供的线性 dma-buf。 */
#ifndef LD_GFX_H
#define LD_GFX_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    uint8_t  *pixels;   /* framebuffer 起始地址 */
    uint32_t  width;
    uint32_t  height;
    uint32_t  stride;   /* 每行字节数 */
} ld_fb_t;

typedef struct {
    uint8_t r, g, b, a;
} ld_color_t;

/* 常用配色（移动深色主题） */
static const ld_color_t LD_BG      = {0x12, 0x16, 0x1e, 0xff};
static const ld_color_t LD_PANEL   = {0x1e, 0x25, 0x33, 0xff};
static const ld_color_t LD_ACCENT  = {0x4a, 0x90, 0xd9, 0xff};
static const ld_color_t LD_TEXT    = {0xec, 0xf0, 0xf5, 0xff};
static const ld_color_t LD_DIM     = {0x8a, 0x97, 0xa8, 0xff};

void ld_fb_clear(ld_fb_t *fb, ld_color_t c);
void ld_fill_rect(ld_fb_t *fb, int x, int y, int w, int h, ld_color_t c);
void ld_fill_rect_alpha(ld_fb_t *fb, int x, int y, int w, int h, ld_color_t c, uint8_t alpha);
void ld_hline(ld_fb_t *fb, int x, int y, int w, ld_color_t c);
void ld_draw_text(ld_fb_t *fb, int x, int y, const char *text, ld_color_t c, int scale);
int  ld_text_width(const char *text, int scale);

/* 圆角矩形（用于窗口/卡片） */
void ld_fill_roundrect(ld_fb_t *fb, int x, int y, int w, int h, int r, ld_color_t c);

#endif
