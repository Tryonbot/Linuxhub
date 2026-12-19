/* ld_apps.c - dock 应用启动器实现。见 ld_apps.h。 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ld_apps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>

#define APPS_CONF "/opt/lite-desktop/apps.conf"
#define LOG_FILE  "/tmp/doro-lite-apps.log"

/* rootfs 里已存在、且原生支持 Wayland 后端的应用。
 * 这三个包已从 purge 白名单移除，会随镜像保留：
 *   nautilus          = GTK4 文件管理器
 *   gnome-terminal    = GTK3/VTE 终端（走 Wayland，非 X11 的 xterm）
 *   gnome-text-editor = GTK4 文本编辑器
 * 都依赖 D-Bus session，会话脚本在 exec lite-desktop 前已启动它，
 * 子进程继承 DBUS_SESSION_BUS_ADDRESS。 */
static const ld_app_t DEFAULT_APPS[] = {
    { "FILES",  "exec nautilus --new-window" },
    { "TERM",   "exec gnome-terminal --wait" },
    { "EDITOR", "exec gnome-text-editor" },
    /* Firefox：原生 Wayland 后端 + 软件渲染（本环境无 EGL/dmabuf 导入）。
     * MOZ_ENABLE_WAYLAND=1 强制 Gecko 走 Wayland 而非 X11/Xwayland；
     * 软件渲染相关变量在 ld_apps_launch 里统一注入。 */
    { "WEB",    "exec /opt/firefox/firefox --new-window" },
};
#define DEFAULT_COUNT (sizeof(DEFAULT_APPS)/sizeof(DEFAULT_APPS[0]))

static pid_t child_pids[LD_MAX_APPS];

static void log_line(const char *msg)
{
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    fprintf(f, "%s\n", msg);
    fclose(f);
}

int ld_apps_load(ld_apps_t *out)
{
    memset(out, 0, sizeof(*out));
    memset(child_pids, 0, sizeof(child_pids));

    FILE *f = fopen(APPS_CONF, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && out->count < LD_MAX_APPS) {
            char *nl = strchr(line, '\n'); if (nl) *nl = 0;
            char *cr = strchr(line, '\r'); if (cr) *cr = 0;
            if (!line[0] || line[0] == '#') continue;
            char *bar = strchr(line, '|');
            if (!bar) continue;
            *bar = 0;
            const char *label = line;
            const char *cmd = bar + 1;
            snprintf(out->apps[out->count].label, sizeof(out->apps[0].label), "%s", label);
            snprintf(out->apps[out->count].cmd, sizeof(out->apps[0].cmd), "%s", cmd);
            out->count++;
        }
        fclose(f);
    }
    /* 配置文件存在但一条有效都没有，或文件不存在 -> 用默认列表 */
    if (out->count == 0) {
        int n = DEFAULT_COUNT > LD_MAX_APPS ? LD_MAX_APPS : (int)DEFAULT_COUNT;
        for (int i = 0; i < n; i++) out->apps[i] = DEFAULT_APPS[i];
        out->count = n;
    }
    return out->count;
}

bool ld_apps_launch(const ld_apps_t *apps, int index)
{
    if (!apps || index < 0 || index >= apps->count) return false;

    pid_t pid = fork();
    if (pid < 0) {
        log_line("fork failed");
        return false;
    }
    if (pid == 0) {
        /* 子进程：脱离控制终端，避免应用退出影响 compositor */
        setsid();
        /* 确保原生 Wayland 后端；compositor 已 export 其余环境变量 */
        setenv("GDK_BACKEND", "wayland", 1);
        setenv("CLUTTER_BACKEND", "wayland", 1);
        setenv("XDG_SESSION_TYPE", "wayland", 1);
        /* Firefox/Gecko：强制原生 Wayland 后端并关掉对 EGL/dmabuf 的依赖。
         * lite-desktop 只有 wl_shm 软件合成，没有 EGL/dmabuf 导入；Firefox 默认
         * 走 WebRender+EGL 会因 bind 不到显示而退回或崩溃。这里强制软件渲染：
         * MOZ_ENABLE_WAYLAND=1 选 Wayland 后端；LIBGL_ALWAYS_SOFTWARE + llvmpipe
         * 让 GDK/WebRender 用 CPU 渲染并把结果经 wl_shm 交给 compositor。
         * 沙箱在 user.js 里已全关；这里补环境变量以防子进程沿用到宿主配置。 */
        setenv("MOZ_ENABLE_WAYLAND", "1", 1);
        setenv("GALLIUM_DRIVER", "llvmpipe", 1);
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        setenv("MOZ_DISABLE_CONTENT_SANDBOX", "1", 1);
        setenv("MOZ_DISABLE_GPU_SANDBOX", "1", 1);
        setenv("MOZ_DISABLE_RDD_SANDBOX", "1", 1);
        setenv("MOZ_DISABLE_SOCKET_PROCESS_SANDBOX", "1", 1);
        /* 用 /bin/sh -c 执行，支持参数；exec 保证 sh 被应用替换 */
        execl("/bin/sh", "sh", "-c", apps->apps[index].cmd, (char *)NULL);
        /* 走到这里说明 exec 失败 */
        char buf[512];
        snprintf(buf, sizeof(buf), "exec failed for '%s': %s",
                 apps->apps[index].cmd, strerror(errno));
        log_line(buf);
        _exit(127);
    }
    child_pids[index] = pid;
    char buf[512];
    snprintf(buf, sizeof(buf), "launched [%s] pid=%d cmd=%s",
             apps->apps[index].label, (int)pid, apps->apps[index].cmd);
    log_line(buf);
    return true;
}

bool ld_apps_is_running(int index)
{
    if (index < 0 || index >= LD_MAX_APPS) return false;
    pid_t p = child_pids[index];
    if (p <= 0) return false;
    /* kill(pid,0) 对僵尸也返回成功，所以先 reap */
    return kill(p, 0) == 0;
}

void ld_apps_mark_started(int index)
{
    (void)index; /* pid 在 launch 时已记录 */
}

void ld_apps_reap(void)
{
    for (;;) {
        pid_t p = waitpid(-1, NULL, WNOHANG);
        if (p <= 0) break;
        for (int i = 0; i < LD_MAX_APPS; i++)
            if (child_pids[i] == p) child_pids[i] = 0;
    }
}
