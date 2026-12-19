/* input_test.c - 验证 compositor 的 pointer/keyboard 事件是否真正送达 GTK 风格客户端。
 *
 * 客户端：绑定 wl_seat -> get_pointer/get_keyboard，注册完整 listener，
 *         创建 xdg surface + shm buffer + commit（模拟真实应用窗口）。
 * 父进程：dispatch 让客户端建窗，然后 ld_wl_pointer(DOWN) 建立焦点，
 *         ld_wl_key(DOWN/UP, evdev=30 'A')，再 dispatch。
 * 断言：客户端收到 keyboard.keymap + enter + key，pointer.enter + button。
 */
#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ld_wayland.h"

#define FB_W 800
#define FB_H 600
#define WIN_SIDE 200
#define WIN_X 30
#define WIN_Y 64

static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;
static struct wl_seat *g_seat;

/* 接收计数，通过管道写回父进程用文件传递 */
static int g_got_keymap = 0, g_got_kb_enter = 0, g_got_key = 0;
static unsigned int g_keys[64]; static int g_nkeys=0;
static int g_got_ptr_enter = 0, g_got_ptr_button = 0;
static const char *g_result_path = "/tmp/ld_input_result.txt";

/* ---- keyboard listener ---- */
static void kb_keymap(void *d, struct wl_keyboard *kb, uint32_t fmt, int32_t fd, uint32_t sz){
    (void)d;(void)kb;(void)fmt;(void)fd;(void)sz; g_got_keymap = 1;
    fprintf(stderr,"[client] keyboard.keymap fmt=%u size=%u\n",fmt,sz);
}
static void kb_enter(void *d, struct wl_keyboard *kb, uint32_t s, struct wl_surface *su, struct wl_array *keys){
    (void)d;(void)kb;(void)s;(void)su;(void)keys; g_got_kb_enter = 1;
    fprintf(stderr,"[client] keyboard.enter keys=%zu\n", keys->size);
}
static void kb_leave(void *d, struct wl_keyboard *kb, uint32_t s, struct wl_surface *su){(void)d;(void)kb;(void)s;(void)su;}
static void kb_key(void *d, struct wl_keyboard *kb, uint32_t s, uint32_t t, uint32_t key, uint32_t state){
    (void)d;(void)kb;(void)s; g_got_key = 1;
    if(state==1 && g_nkeys<64) g_keys[g_nkeys++]=key;
    fprintf(stderr,"[client] keyboard.key keycode=%u state=%u\n", key, state);
}
static void kb_mod(void *d, struct wl_keyboard *kb, uint32_t s,uint32_t a,uint32_t b,uint32_t c,uint32_t e){(void)d;(void)kb;(void)s;(void)a;(void)b;(void)c;(void)e;}
static void kb_repeat(void*d,struct wl_keyboard*kb,int32_t r,int32_t d2){(void)d;(void)kb;(void)r;(void)d2;}
static const struct wl_keyboard_listener kb_l = {kb_keymap,kb_enter,kb_leave,kb_key,kb_mod,kb_repeat};

/* ---- pointer listener ---- */
static void ptr_enter(void *d,struct wl_pointer *p,uint32_t s,struct wl_surface *su,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;(void)s;(void)su;(void)x;(void)y;g_got_ptr_enter=1;fprintf(stderr,"[client] pointer.enter\n");}
static void ptr_leave(void *d,struct wl_pointer *p,uint32_t s,struct wl_surface *su){(void)d;(void)p;(void)s;(void)su;}
static void ptr_motion(void *d,struct wl_pointer *p,uint32_t t,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;(void)t;(void)x;(void)y;}
static void ptr_button(void *d,struct wl_pointer *p,uint32_t s,uint32_t t,uint32_t b,uint32_t st){(void)d;(void)p;(void)s;(void)t;(void)b;g_got_ptr_button=1;fprintf(stderr,"[client] pointer.button btn=%x state=%u\n",b,st);}
static void ptr_axis(void *d,struct wl_pointer *p,uint32_t t,uint32_t o,wl_fixed_t v){(void)d;(void)p;(void)t;(void)o;(void)v;}
static void ptr_frame(void *d,struct wl_pointer *p){(void)d;(void)p;}
static void ptr_axis_src(void *d,struct wl_pointer *p,uint32_t s){(void)d;(void)p;(void)s;}
static void ptr_axis_val(void *d,struct wl_pointer *p,uint32_t a,wl_fixed_t v){(void)d;(void)p;(void)a;(void)v;}
static void ptr_axis_stop(void *d,struct wl_pointer *p,uint32_t a){(void)d;(void)p;(void)a;}
static const struct wl_pointer_listener ptr_l={ptr_enter,ptr_leave,ptr_motion,ptr_button,ptr_axis,ptr_frame,ptr_axis_src,ptr_axis_val,ptr_axis_stop};


static void reg_global(void *d,struct wl_registry *r,uint32_t id,const char *ifc,uint32_t v){
    (void)d;
    if(!strcmp(ifc,"wl_compositor")) g_comp=wl_registry_bind(r,id,&wl_compositor_interface,v>5?5:v);
    else if(!strcmp(ifc,"wl_shm")) g_shm=wl_registry_bind(r,id,&wl_shm_interface,v>1?1:v);
    else if(!strcmp(ifc,"wl_seat")) g_seat=wl_registry_bind(r,id,&wl_seat_interface,v>5?5:v);
}
static void reg_remove(void *d,struct wl_registry *r,uint32_t id){(void)d;(void)r;(void)id;}
static const struct wl_registry_listener reg_l={reg_global,reg_remove};

static int run_client(const char *sock){
    struct wl_display *d=wl_display_connect(sock);
    if(!d){fprintf(stderr,"[client] connect failed\n");return 1;}
    struct wl_registry *r=wl_display_get_registry(d);
    wl_registry_add_listener(r,&reg_l,NULL);
    wl_display_roundtrip(d);
    if(!g_comp||!g_shm||!g_seat){fprintf(stderr,"[client] missing globals comp=%p shm=%p seat=%p\n",(void*)g_comp,(void*)g_shm,(void*)g_seat);return 2;}

    /* 绑定 pointer + keyboard（和 GTK 一样） */
    struct wl_pointer *p=wl_seat_get_pointer(g_seat);
    wl_pointer_add_listener(p,&ptr_l,NULL);
    struct wl_keyboard *kb=wl_seat_get_keyboard(g_seat);
    wl_keyboard_add_listener(kb,&kb_l,NULL);

    size_t sz=WIN_SIDE*WIN_SIDE*4;
    int fd=memfd_create("ldin",0); ftruncate(fd,(off_t)sz);
    unsigned char *pix=mmap(NULL,sz,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    memset(pix,0xff,sz);
    struct wl_shm_pool *pool=wl_shm_create_pool(g_shm,fd,(int32_t)sz);
    struct wl_buffer *buf=wl_shm_pool_create_buffer(pool,0,WIN_SIDE,WIN_SIDE,WIN_SIDE*4,WL_SHM_FORMAT_ARGB8888);
    struct wl_surface *su=wl_compositor_create_surface(g_comp);
    wl_surface_attach(su,buf,0,0); wl_surface_commit(su);
    wl_display_roundtrip(d);
    fprintf(stderr,"[client] window committed, waiting for events\n");

    /* 保持连接足够久，接收父进程发来的 input 事件 */
    for(int i=0;i<100;i++){ wl_display_dispatch(d); usleep(30000); }

    /* 写结果 */
    FILE *f=fopen(g_result_path,"w");
    if(f){fprintf(f,"%d %d %d %d %d\n",g_got_keymap,g_got_kb_enter,g_got_key,g_got_ptr_enter,g_got_ptr_button);
          for(int i=0;i<g_nkeys;i++) fprintf(f,"K%u ",g_keys[i]); fprintf(f,"\n"); fclose(f);}
    fprintf(stderr,"[client]RESULT keymap=%d kb_enter=%d key=%d ptr_enter=%d ptr_button=%d\n",g_got_keymap,g_got_kb_enter,g_got_key,g_got_ptr_enter,g_got_ptr_button);

    wl_buffer_destroy(buf); wl_shm_pool_destroy(pool);
    wl_keyboard_destroy(kb); wl_pointer_destroy(p);
    wl_surface_destroy(su); wl_display_disconnect(d);
    munmap(pix,sz); close(fd);
    return 0;
}

int main(void){
    char dir[]="/tmp/ldinXXXXXX"; if(!mkdtemp(dir)){perror("mkdtemp");return 1;}
    setenv("XDG_RUNTIME_DIR",dir,1);
    unlink(g_result_path);

    ld_wl_t *wl=ld_wl_create(FB_W,FB_H,"ld-in-0");
    if(!wl){fprintf(stderr,"compositor create failed\n");return 1;}

    unsigned char *fb=calloc(FB_W*FB_H,4);
    ld_fb_t f={fb,FB_W,FB_H,FB_W*4};

    pid_t pid=fork();
    if(pid==0){ int rc=run_client("ld-in-0"); _exit(rc); }

    /* 等客户端建窗 */
    time_t t0=time(NULL);
    while(time(NULL)-t0<2 && !ld_wl_has_windows(wl)){
        ld_wl_dispatch(wl,10); ld_wl_composite(wl,&f); usleep(10000);
    }
    fprintf(stderr,"[test] windows ready=%d ptr_res=%p kb_res=%p focused=%p\n",
            ld_wl_has_windows(wl),(void*)wl->pointer_res,(void*)wl->keyboard_res,(void*)wl->focused);

    /* 点击窗口中心建立 pointer + keyboard 焦点 */
    float cx=WIN_X+WIN_SIDE/2.0f, cy=WIN_Y+WIN_SIDE/2.0f;
    ld_wl_pointer(wl,0,cx,cy); /* DOWN */
    ld_wl_pointer(wl,1,cx,cy); /* UP */
    usleep(100000);
    ld_wl_dispatch(wl,50); ld_wl_composite(wl,&f); ld_wl_send_frames(wl);

    /* 发文本事件：模拟软键盘输入 "ls\n" */
    ld_wl_text(wl, "ls\n", 3);
    ld_wl_dispatch(wl,200); ld_wl_composite(wl,&f); ld_wl_send_frames(wl);
    usleep(300000);
    ld_wl_dispatch(wl,200);

    int child_rc=0; waitpid(pid,&child_rc,0);

    int km=0,ke=0,ky=0,pe=0,pb=0;
    FILE *rf=fopen(g_result_path,"r");
    if(rf){ if(fscanf(rf,"%d %d %d %d %d",&km,&ke,&ky,&pe,&pb)==5){} fclose(rf); }

    printf("client_rc=%d keymap=%d kb_enter=%d key=%d ptr_enter=%d ptr_button=%d\n",child_rc,km,ke,ky,pe,pb);
    { FILE *kf=fopen(g_result_path,"r"); if(kf){char line[512];fgets(line,sizeof line,kf);fgets(line,sizeof line,kf);printf("keys: %s\n",line);fclose(kf);} }
    int pass = (child_rc==0 && km && ke && ky && pe && pb);
    printf("RESULT: %s\n", pass?"PASS":"FAIL");

    ld_wl_destroy(wl); free(fb);
    return pass?0:1;
}
