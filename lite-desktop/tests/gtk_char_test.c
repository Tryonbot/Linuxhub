/* gtk_char_test.c - 端到端验证按键产生的真实字符。
 * 真实 GTK GtkEntry 预填 "abc"，compositor 发 backspace(evdev 14)，
 * 读 entry 文本：应为 "ab"；若为 "abcu" 之类则复现"backspace→u"。 */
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


static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer d)
{
    (void)w;(void)d;
    fprintf(stderr,"[GTK] key-> keycode=%u keyval='%s' string='%s'\n",
            e->hardware_keycode, gdk_keyval_name(e->keyval), e->string?e->string:"");
    return FALSE;
}

static GtkWidget *g_entry;
static int g_pipe;

static void on_changed(GtkEditable *e, gpointer d)
{
    (void)e;(void)d;
    const char *t = gtk_entry_get_text(GTK_ENTRY(g_entry));
    char msg[140]; int n=snprintf(msg,sizeof(msg),"TXT:%s\n",t);
    if(g_pipe>=0) write(g_pipe,msg,n);
}

static int run_gtk_client(const char *dir, const char *sock, int pfd)
{
    char wp[256]; snprintf(wp,sizeof(wp),"%s",dir);
    setenv("XDG_RUNTIME_DIR",wp,1); setenv("WAYLAND_DISPLAY",sock,1);
    setenv("GDK_BACKEND","wayland",1); setenv("XDG_SESSION_TYPE","wayland",1);
    gtk_init(NULL,NULL);
    GtkWidget *win=gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g_entry=gtk_entry_new();
    gtk_container_add(GTK_CONTAINER(win),g_entry);
    gtk_window_set_title(GTK_WINDOW(win),"GTKCHAR");
    gtk_window_set_default_size(GTK_WINDOW(win),300,120);
    gtk_widget_show_all(win);
    g_pipe=pfd;
    g_signal_connect(g_entry,"changed",G_CALLBACK(on_changed),NULL);
    g_signal_connect(g_entry,"key-press-event",G_CALLBACK(on_key),NULL);
    gtk_entry_set_text(GTK_ENTRY(g_entry),"");
    gtk_widget_grab_focus(g_entry);

    GTimer *tm=g_timer_new();
    while(g_timer_elapsed(tm,NULL)<5.0){
        while(gtk_events_pending()) gtk_main_iteration();
        usleep(10000);
    }
    return 0;
}

int main(void)
{
    char dir[]="/tmp/ldgtkcharXXXXXX"; if(!mkdtemp(dir))return 1;
    setenv("XDG_RUNTIME_DIR",dir,1);
    ld_wl_t *wl=ld_wl_create(FB_W,FB_H,"ld-chr-0");
    if(!wl)return 1;
    unsigned char *mem=calloc(FB_W*FB_H,4);
    ld_fb_t fb={mem,FB_W,FB_H,FB_W*4};
    int pfd[2]; pipe(pfd);

    pid_t pid=fork();
    if(pid==0){close(pfd[0]);return run_gtk_client(dir,ld_wl_socket_name(wl),pfd[1]);}
    close(pfd[1]);

    struct timespec ts={0,20000000};
    for(int i=0;i<100;i++){ld_wl_dispatch(wl,20);nanosleep(&ts,NULL);}

    /* 点窗口设焦点 */
    ld_wl_pointer(wl,-1,150.0f,124.0f);
    ld_wl_pointer(wl,0,150.0f,124.0f);
    ld_wl_pointer(wl,1,150.0f,124.0f);
    ld_wl_dispatch(wl,50);

    /* 输入 'u' (evdev 22)，再发 backspace (evdev 14) */
    ld_wl_key(wl,0,22); ld_wl_key(wl,1,22); ld_wl_dispatch(wl,50);
    ld_wl_key(wl,0,14); ld_wl_key(wl,1,14); ld_wl_dispatch(wl,50);
    for(int i=0;i<20;i++){ld_wl_dispatch(wl,20);nanosleep(&ts,NULL);}

    /* 让 GTK 回报当前 entry 文本：再 fork 一个信号不现实，改用 pipe 在子进程定时写 */
    /* 简化：子进程在退出前写；这里先关写端读最终文本 */
    char buf[1024]={0};
    ssize_t n=read(pfd[0],buf,sizeof(buf)-1);
    fprintf(stderr,"[test] entry changed events:\n%s",buf);
    fprintf(stderr,"[test] 期望: 发 u 出现 'TXT:u', 发 backspace 出现 'TXT:'(空)\n");

    waitpid(pid,NULL,0);
    return 0;
}
