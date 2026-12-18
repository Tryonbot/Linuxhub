/* ld_apps.h - dock 应用启动器：把 dock 图标映射到真实 Linux GUI 应用。
 *
 * 点击 dock 图标时用 fork+exec 启动应用。应用继承 compositor 的环境变量：
 *   WAYLAND_DISPLAY / XDG_RUNTIME_DIR / GDK_BACKEND=wayland /
 *   DBUS_SESSION_BUS_ADDRESS / LD_LIBRARY_PATH
 * 因此原生 Wayland 客户端（GTK3/4、SDL2）会自动连到我们的 compositor 开窗。
 *
 * 应用列表：优先读 /opt/lite-desktop/apps.conf（每行 "标签|命令"），
 * 读不到则用编译进来的默认列表（rootfs 里已存在的应用）。
 */
#ifndef LD_APPS_H
#define LD_APPS_H

#include <stdbool.h>

#define LD_MAX_APPS 6

typedef struct {
    char label[24];   /* dock 上显示的短标签 */
    char cmd[256];    /* 要 exec 的命令行（用 /bin/sh -c 执行） */
} ld_app_t;

typedef struct ld_apps_t {
    ld_app_t apps[LD_MAX_APPS];
    int count;
} ld_apps_t;

/* 加载应用列表（配置优先，否则默认）。返回实际数量。 */
int ld_apps_load(ld_apps_t *out);

/* 启动第 index 个应用；非阻塞（fork 后父进程立即返回）。
 * 返回 true 表示 fork 成功。 */
bool ld_apps_launch(const ld_apps_t *apps, int index);

/* 记录某应用是否正在运行（用于 dock 高亮）。 */
bool ld_apps_is_running(int index);
void ld_apps_mark_started(int index);
void ld_apps_reap(void); /* 回收已退出的子进程，避免僵尸 */

#endif
