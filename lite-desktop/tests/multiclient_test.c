/* multiclient_test.c - 验证多客户端下输入事件不串台。
 *
 * 两个独立客户端进程，各自绑定 wl_seat 的 pointer/keyboard，各建一个窗口。
 * 父进程点击【第二个】窗口并打字。断言：
 *   - 客户端2 收到 pointer.enter/button + keyboard.enter/key
 *   - 客户端1 不应收到 pointer.enter/button/key（证明用了各自的 resource，没串台）
 *
 * 这正是真机 gnome-terminal(独立进程) + 其他客户端 的场景。修复前用全局
 * pointer_res/keyboard_res 会把事件发给最后绑定 seat 的客户端 → 串台/被杀。
 */
#include <wayland-client.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <poll.h>

#include "ld_wayland.h"

#define FB_W 800
#define FB_H 600
#define WIN_SIDE 160

/* 每个客户端的全局状态（进程内单例即可） */
static struct wl_compositor *g_comp;
static struct wl_shm *g_shm;
static struct wl_seat *g_seat;
static int g_kb_enter=0,g_key=0,g_ptr_enter=0,g_ptr_button=0,g_keymap=0;
static unsigned int g_keys[64]; static int g_nkeys=0;
static const char *g_result;

static void kb_keymap(void*d,struct wl_keyboard*kb,uint32_t f,int32_t fd,uint32_t s){(void)d;(void)kb;(void)f;(void)fd;(void)s;g_keymap=1;}
static void kb_enter(void*d,struct wl_keyboard*kb,uint32_t s,struct wl_surface*su,struct wl_array*k){(void)d;(void)kb;(void)s;(void)su;(void)k;g_kb_enter=1;}
static void kb_leave(void*d,struct wl_keyboard*kb,uint32_t s,struct wl_surface*su){(void)d;(void)kb;(void)s;(void)su;}
static void kb_key(void*d,struct wl_keyboard*kb,uint32_t s,uint32_t t,uint32_t key,uint32_t st){(void)d;(void)kb;(void)s;(void)t;if(st==1&&g_nkeys<64)g_keys[g_nkeys++]=key;g_key=1;}
static void kb_mod(void*d,struct wl_keyboard*kb,uint32_t s,uint32_t a,uint32_t b,uint32_t c,uint32_t e){(void)d;(void)kb;(void)s;(void)a;(void)b;(void)c;(void)e;}
static void kb_repeat(void*d,struct wl_keyboard*kb,int32_t r,int32_t d2){(void)d;(void)kb;(void)r;(void)d2;}
static const struct wl_keyboard_listener kb_l={kb_keymap,kb_enter,kb_leave,kb_key,kb_mod,kb_repeat};

static void ptr_enter(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*su,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;(void)s;(void)su;(void)x;(void)y;g_ptr_enter=1;}
static void ptr_leave(void*d,struct wl_pointer*p,uint32_t s,struct wl_surface*su){(void)d;(void)p;(void)s;(void)su;}
static void ptr_motion(void*d,struct wl_pointer*p,uint32_t t,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;(void)t;(void)x;(void)y;}
static void ptr_button(void*d,struct wl_pointer*p,uint32_t s,uint32_t t,uint32_t b,uint32_t st){(void)d;(void)p;(void)s;(void)t;(void)b;(void)st;g_ptr_button=1;}
static void ptr_axis(void*d,struct wl_pointer*p,uint32_t t,uint32_t o,wl_fixed_t v){(void)d;(void)p;(void)t;(void)o;(void)v;}
static void ptr_frame(void*d,struct wl_pointer*p){(void)d;(void)p;}
static void ptr_axis_src(void*d,struct wl_pointer*p,uint32_t s){(void)d;(void)p;(void)s;}
static void ptr_axis_val(void*d,struct wl_pointer*p,uint32_t a,wl_fixed_t v){(void)d;(void)p;(void)a;(void)v;}
static void ptr_axis_stop(void*d,struct wl_pointer*p,uint32_t a){(void)d;(void)p;(void)a;}
static const struct wl_pointer_listener ptr_l={ptr_enter,ptr_leave,ptr_motion,ptr_button,ptr_axis,ptr_frame,ptr_axis_src,ptr_axis_val,ptr_axis_stop};

static void reg_global(void*d,struct wl_registry*r,uint32_t id,const char*ifc,uint32_t v){
    (void)d;
    if(!strcmp(ifc,"wl_compositor"))g_comp=wl_registry_bind(r,id,&wl_compositor_interface,v>5?5:v);
    else if(!strcmp(ifc,"wl_shm"))g_shm=wl_registry_bind(r,id,&wl_shm_interface,v>1?1:v);
    else if(!strcmp(ifc,"wl_seat"))g_seat=wl_registry_bind(r,id,&wl_seat_interface,v>5?5:v);
}
static void reg_remove(void*d,struct wl_registry*r,uint32_t id){(void)d;(void)r;(void)id;}
static const struct wl_registry_listener reg_l={reg_global,reg_remove};

/* argv: sock  result_path  win_x  win_y */
static int run_client(const char*sock,const char*result,int wx,int wy){
    g_result=result;
    struct wl_display*d=wl_display_connect(sock);
    if(!d){fprintf(stderr,"[c wx=%d] connect failed\n",wx);return 1;}
    struct wl_registry*r=wl_display_get_registry(d);
    wl_registry_add_listener(r,&reg_l,NULL); wl_display_roundtrip(d);
    if(!g_comp||!g_shm||!g_seat){fprintf(stderr,"[c wx=%d] missing globals\n",wx);return 2;}

    struct wl_pointer*p=wl_seat_get_pointer(g_seat); wl_pointer_add_listener(p,&ptr_l,NULL);
    struct wl_keyboard*kb=wl_seat_get_keyboard(g_seat); wl_keyboard_add_listener(kb,&kb_l,NULL);

    size_t sz=WIN_SIDE*WIN_SIDE*4;
    int fd=memfd_create("ldmc",0); ftruncate(fd,(off_t)sz);
    unsigned char*pix=mmap(NULL,sz,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0); memset(pix,0xff,sz);
    struct wl_shm_pool*pool=wl_shm_create_pool(g_shm,fd,(int32_t)sz);
    struct wl_buffer*buf=wl_shm_pool_create_buffer(pool,0,WIN_SIDE,WIN_SIDE,WIN_SIDE*4,WL_SHM_FORMAT_ARGB8888);
    struct wl_surface*su=wl_compositor_create_surface(g_comp);
    wl_surface_attach(su,buf,0,0); wl_surface_commit(su);
    wl_display_roundtrip(d);
    /* compositor 需要知道 surface 位置：它固定在(30,64)，与 wx/wy 无关。
     * 两个客户端窗口会重叠；父进程点中心命中【最上层】(链表尾=后建的那个)。
     * 这里用不同创建顺序区分：客户端2 后建 → 最上层。 */
    fprintf(stderr,"[c wx=%d] window committed\n",wx);

    /* 非阻塞 + 超时，避免 frame callback 导致 dispatch 永久阻塞 */
    for(int i=0;i<150;i++){
        wl_display_dispatch_pending(d);
        struct pollfd pfd={wl_display_get_fd(d),POLLIN,0};
        poll(&pfd,1,20);
        if(pfd.revents&POLLIN) wl_display_dispatch(d);
        wl_display_flush(d);
    }

    FILE*f=fopen(g_result,"w");
    if(f){fprintf(f,"%d %d %d %d %d %d\n",g_keymap,g_kb_enter,g_key,g_ptr_enter,g_ptr_button,g_nkeys);
          for(int i=0;i<g_nkeys;i++)fprintf(f,"K%u ",g_keys[i]);fprintf(f,"\n");fclose(f);}
    fprintf(stderr,"[c wx=%d] RESULT km=%d ke=%d key=%d pe=%d pb=%d nk=%d\n",wx,g_keymap,g_kb_enter,g_key,g_ptr_enter,g_ptr_button,g_nkeys);

    wl_buffer_destroy(buf); wl_shm_pool_destroy(pool);
    wl_keyboard_destroy(kb); wl_pointer_destroy(p); wl_surface_destroy(su);
    wl_display_disconnect(d); munmap(pix,sz); close(fd);
    return 0;
}

int main(void){
    char dir[]="/tmp/ldmcXXXXXX"; if(!mkdtemp(dir)){perror("mkdtemp");return 1;}
    setenv("XDG_RUNTIME_DIR",dir,1);
    const char*r1="/tmp/ldmc_c1.txt", *r2="/tmp/ldmc_c2.txt";
    unlink(r1); unlink(r2);

    ld_wl_t*wl=ld_wl_create(FB_W,FB_H,"ld-mc-0");
    if(!wl){fprintf(stderr,"compositor create failed\n");return 1;}
    unsigned char*fb=calloc(FB_W*FB_H,4);
    ld_fb_t f={fb,FB_W,FB_H,FB_W*4};

    /* 先起客户端1，等它建窗；再起客户端2（后建=最上层） */
    pid_t p1=fork();
    if(p1==0){int rc=run_client("ld-mc-0",r1,30,64);_exit(rc);}
    time_t t0=time(NULL);
    while(time(NULL)-t0<3 && !ld_wl_has_windows(wl)){ld_wl_dispatch(wl,10);ld_wl_composite(wl,&f);usleep(10000);}
    usleep(200000); ld_wl_dispatch(wl,50); ld_wl_composite(wl,&f);

    pid_t p2=fork();
    if(p2==0){int rc=run_client("ld-mc-0",r2,30,64);_exit(rc);}
    t0=time(NULL);
    /* 等第二个 surface mapped：数一下 surfaces 里 mapped 的数量 */
    while(time(NULL)-t0<3){ld_wl_dispatch(wl,10);ld_wl_composite(wl,&f);usleep(10000);}
    fprintf(stderr,"[test] inputs=%p kb_res=%p focused=%p\n",wl->inputs,(void*)wl->keyboard_res,(void*)wl->focused);

    /* 点窗口中心（命中链表尾=客户端2 的窗口） */
    float cx=30+WIN_SIDE/2.0f, cy=64+WIN_SIDE/2.0f;
    ld_wl_pointer(wl,0,cx,cy); ld_wl_pointer(wl,1,cx,cy);
    ld_wl_dispatch(wl,50); ld_wl_composite(wl,&f); ld_wl_send_frames(wl);
    /* 打字 */
    ld_wl_text(wl,"ls\n",3);
    ld_wl_dispatch(wl,200); ld_wl_composite(wl,&f); ld_wl_send_frames(wl);
    usleep(400000); ld_wl_dispatch(wl,200);

    int rc1=0,rc2=0; waitpid(p1,&rc1,0); waitpid(p2,&rc2,0);

    int km1=0,ke1=0,ky1=0,pe1=0,pb1=0,nk1=0;
    int km2=0,ke2=0,ky2=0,pe2=0,pb2=0,nk2=0;
    FILE*f1=fopen(r1,"r"); if(f1){fscanf(f1,"%d %d %d %d %d %d",&km1,&ke1,&ky1,&pe1,&pb1,&nk1);fclose(f1);}
    FILE*f2=fopen(r2,"r"); if(f2){fscanf(f2,"%d %d %d %d %d %d",&km2,&ke2,&ky2,&pe2,&pb2,&nk2);fclose(f2);}

    printf("client1(bottom): keymap=%d kb_enter=%d key=%d ptr_enter=%d ptr_button=%d nkeys=%d\n",km1,ke1,ky1,pe1,pb1,nk1);
    printf("client2(top)   : keymap=%d kb_enter=%d key=%d ptr_enter=%d ptr_button=%d nkeys=%d\n",km2,ke2,ky2,pe2,pb2,nk2);

    /* 断言：客户端2 收到按键/点击；客户端1 不应收到 enter/button/key（不串台） */
    int pass = (rc1==0 && rc2==0)
            && (pe2 && pb2 && ke2 && ky2 && nk2>=3)
            && (!pe1 && !pb1 && !ky1);
    printf("RESULT: %s\n", pass?"PASS":"FAIL");
    ld_wl_destroy(wl); free(fb);
    return pass?0:1;
}
