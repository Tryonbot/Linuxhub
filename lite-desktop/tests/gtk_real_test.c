/* gtk_real_test.c - 用真实 GTK3 客户端复现真机 pr=0/kr=0 问题。
 *
 * 父进程：启动 lite-desktop compositor，持续 dispatch。
 * 子进程：真实 gtk_init + GtkWindow（GDK_BACKEND=wayland），连到 compositor。
 * 父进程：等 GTK 窗口 mapped 后，调用 ld_wl_pointer 点窗口位置，
 *         读取诊断行，检查 pr/kr 是否为 0（即 pointer/keyboard resource 是否绑上）。
 *
 * 这不像手写模拟客户端——GTK3 会按它自己的逻辑决定是否 get_pointer/get_keyboard，
 * 与真机 gnome-terminal 一致。 */
#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ld_wayland.h"

#define FB_W 800
#define FB_H 600

static int run_gtk_client(const char *sockdir, const char *sock)
{
    char wp[256];
    snprintf(wp, sizeof(wp), "%s", sockdir);
    setenv("XDG_RUNTIME_DIR", wp, 1);
    setenv("WAYLAND_DISPLAY", sock, 1);
    setenv("GDK_BACKEND", "wayland", 1);
    setenv("WAYLAND_DEBUG", "1", 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);

    gtk_init(NULL, NULL);
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(win), "GTKREAL");
    gtk_window_set_default_size(GTK_WINDOW(win), 200, 120);
    gtk_widget_show_all(win);

    /* 主循环跑 4 秒，给父进程足够时间 dispatch + 点击 */
    guint tid = g_timeout_add(100, NULL, NULL); (void)tid;
    GTimer *timer = g_timer_new();
    while (g_timer_elapsed(timer, NULL) < 4.0) {
        while (gtk_events_pending()) gtk_main_iteration();
        usleep(10000);
    }
    gtk_widget_destroy(win);
    return 0;
}

int main(void)
{
    char dir[] = "/tmp/ldgtkXXXXXX";
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    setenv("XDG_RUNTIME_DIR", dir, 1);

    ld_wl_t *wl = ld_wl_create(FB_W, FB_H, "ld-gtk-0");
    if (!wl) { fprintf(stderr, "compositor create failed\n"); return 1; }
    fprintf(stderr, "[test] socket=%s dir=%s\n", ld_wl_socket_name(wl), dir);

    unsigned char *fbmem = calloc(FB_W * FB_H, 4);
    ld_fb_t fb = { fbmem, FB_W, FB_H, FB_W * 4 };

    pid_t pid = fork();
    if (pid == 0) {
        return run_gtk_client(dir, ld_wl_socket_name(wl));
    }

    /* 父进程：dispatch 3 秒让 GTK 完成映射，然后点窗口看 pr/kr */
    struct timespec ts = {0, 20000000};
    for (int i = 0; i < 100; i++) { ld_wl_dispatch(wl, 20); nanosleep(&ts, NULL); }

    fprintf(stderr, "[test] --- 点击前窗口状态 ---\n");
    fprintf(stderr, "[test] %s\n", ld_wl_diag_line(1));

    /* GTK 窗口默认在 (30,64)，点它中心 (130,124) */
    ld_wl_pointer(wl, 0, 130.0f, 124.0f);
    fprintf(stderr, "[test] --- 点击 (130,124) 后诊断 ---\n");
    fprintf(stderr, "[test] %s\n", ld_wl_diag_line(0));
    fprintf(stderr, "[test] %s\n", ld_wl_diag_line(1));

    /* 再 dispatch + 点一次，模拟第二次点击 */
    for (int i = 0; i < 20; i++) { ld_wl_dispatch(wl, 20); nanosleep(&ts, NULL); }
    ld_wl_pointer(wl, 0, 130.0f, 124.0f);
    fprintf(stderr, "[test] --- 第二次点击后诊断 ---\n");
    fprintf(stderr, "[test] %s\n", ld_wl_diag_line(0));

    waitpid(pid, NULL, 0);
    return 0;
}
