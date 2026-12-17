/* 离屏渲染测试：不依赖 WD daemon，直接把 shell 合成到内存 framebuffer，
 * 输出 PPM（可转 PNG），验证绘制与触摸逻辑正确。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ld_gfx.h"
#include "ld_shell.h"

#define W 1080
#define H 720

int main(void) {
    size_t stride = W * 4;
    uint8_t *buf = calloc(H, stride);
    ld_fb_t fb = { .pixels = buf, .width = W, .height = H, .stride = stride };

    ld_shell_t shell;
    ld_shell_init(&shell, W, H);

    /* 场景1：初始界面 */
    ld_shell_draw(&shell, &fb, 60, 0);
    FILE *f = fopen("tests/frame_initial.ppm", "wb");
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t *p = &buf[y*stride + x*4];
            fwrite(&p[2], 1, 1, f); /* B,G,R -> R,G,B */
            fwrite(&p[1], 1, 1, f);
            fwrite(&p[0], 1, 1, f);
        }
    fclose(f);

    /* 场景2：模拟触摸拖动第一个窗口（点标题栏 + 移动） */
    int bx = shell.wins[0].x, by = shell.wins[0].y;
    ld_shell_touch(&shell, 0, bx + 30, by + 20, W, H);  /* DOWN on title bar */
    ld_shell_touch(&shell, 2, bx + 130, by + 70, W, H);  /* MOVE +100,+50 */
    ld_shell_touch(&shell, 1, bx + 130, by + 70, W, H);  /* UP */
    ld_shell_draw(&shell, &fb, 58, 0);
    f = fopen("tests/frame_dragged.ppm", "wb");
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t *p = &buf[y*stride + x*4];
            fwrite(&p[2], 1, 1, f);
            fwrite(&p[1], 1, 1, f);
            fwrite(&p[0], 1, 1, f);
        }
    fclose(f);

    int moved = 0;
    for (int i = 0; i < shell.count; i++)
        if (shell.wins[i].x != bx || shell.wins[i].y != by) { moved = 1; break; }
    printf("render test OK: windows=%d focus=%d dragged=%d moved=%s\n",
           shell.count, shell.focus_idx, shell.dragging, moved ? "YES" : "NO");
    if (!moved) return 2;
    free(buf);
    return 0;
}
