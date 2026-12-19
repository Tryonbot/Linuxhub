/* gtk_delivery_test.c - 端到端验证：真实 GTK 窗口能否收到 compositor 发的
 * pointer button 与 keyboard key 事件。
 *
 * 子进程：真实 GTK3 窗口，注册 button-press/key-press 计数，通过 pipe 回报。
 * 父进程：启动 compositor，等窗口映射后，点击窗口 + 发按键，读 pipe 计数。
 * 断言：GTK 收到 >=1 次 button 和 >=1 次 key。 */
#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <gdk/gdkwayland.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ld_wayland.h"

#define FB_W 800
#define FB_H 600

static int g_btn = 0, g_key = 0;
static int g_pipe = -1;

static gboolean on_button(GtkWidget *w, GdkEventButton *e, gpointer d)
{
    (void)w;(void)e;(void)d; g_btn++; if(g_pipe>=0){char c='B';write(g_pipe,&c,1);} return TRUE;
}
static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer d)
{
    (void)w;(void)e;(void)d; g_key++; if(g_pipe>=0){char c='K';write(g_pipe,&c,1);} return TRUE;
}

static int run_gtk_client(const char *sockdir, const char *sock, int pipefd)
{
    char wp[256]; snprintf(wp,sizeof(wp),"%s",sockdir);
    setenv("XDG_RUNTIME_DIR",wp,1);
    setenv("WAYLAND_DISPLAY",sock,1);
    setenv("GDK_BACKEND","wayland",1);
    setenv("XDG_SESSION_TYPE","wayland",1);

    g_pipe=pipefd;
    gtk_init(NULL,NULL);
    GtkWidget *win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *entry = gtk_entry_new();
    gtk_container_add(GTK_CONTAINER(win), entry);
    gtk_window_set_title(GTK_WINDOW(win),"GTKDELIV");
    gtk_window_set_default_size(GTK_WINDOW(win),200,120);
    g_signal_connect(win,"button-press-event",G_CALLBACK(on_button),NULL);
    g_signal_connect(entry,"key-press-event",G_CALLBACK(on_key),NULL);
    gtk_widget_show_all(win);
    gtk_widget_grab_focus(entry);

    GTimer *timer=g_timer_new();
    while (g_timer_elapsed(timer,NULL)<8.0) {
        while (gtk_events_pending()) gtk_main_iteration();
        usleep(10000);
    }
    /* 回报计数 */
    close(pipefd);
    return 0;
}

int main(void)
{
    char dir[]="/tmp/ldgtkdXXXXXX";
    if(!mkdtemp(dir)){perror("mkdtemp");return 1;}
    setenv("XDG_RUNTIME_DIR",dir,1);

    ld_wl_t *wl=ld_wl_create(FB_W,FB_H,"ld-gtkd-0");
    if(!wl){fprintf(stderr,"compositor create failed\n");return 1;}

    unsigned char *fbmem=calloc(FB_W*FB_H,4);
    ld_fb_t fb={fbmem,FB_W,FB_H,FB_W*4};
    int pfd[2]; if(pipe(pfd)!=0)return 1;

    pid_t pid=fork();
    if(pid==0){close(pfd[0]); return run_gtk_client(dir,ld_wl_socket_name(wl),pfd[1]);}
    close(pfd[1]);

    struct timespec ts={0,20000000};
    for(int i=0;i<100;i++){ld_wl_dispatch(wl,20);nanosleep(&ts,NULL);}

    /* 点击 GTK 窗口中心：先 enter/motion，再 press+release */
    ld_wl_pointer(wl,-1,130.0f,124.0f);
    ld_wl_pointer(wl,0,130.0f,124.0f);
    ld_wl_pointer(wl,1,130.0f,124.0f);
    ld_wl_dispatch(wl,50);

    /* 发一个按键 'A' (evdev code 30) 给焦点窗口 */
    ld_wl_key(wl,0,30);
    ld_wl_key(wl,1,30);
    ld_wl_dispatch(wl,50);
    for(int i=0;i<20;i++){ld_wl_dispatch(wl,20);nanosleep(&ts,NULL);}

    fprintf(stderr,"[test] diag0: %s\n",ld_wl_diag_line(0));

    char buf[64]; int n=read(pfd[0],buf,sizeof(buf));
    int btn=0,key=0; if(n>0) for(int i=0;i<n;i++){if(buf[i]=='B')btn++;if(buf[i]=='K')key++;}
    fprintf(stderr,"[test] GTK received button=%d key=%d\n",btn,key);
    fprintf(stderr,"[test] RESULT: %s\n",(btn>=1&&key>=1)?"PASS (事件送达 GTK)":"FAIL (事件未送达)");

    waitpid(pid,NULL,0);
    return (btn>=1&&key>=1)?0:1;
}
