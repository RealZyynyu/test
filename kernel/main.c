// NOVA OS Native 0.1: independent freestanding 64-bit kernel (not Linux).
// Boots via the Limine protocol. PS/2 input is intended only for virtual machines.
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <limine.h>
#include "font.h"
#include "raster_font.h"
#include "ps2_mouse.h"
#include "ramfs.h"
#include "pmm.h"
#include "scheduler.h"
#include "pci.h"
#include "interrupts.h"
#include "fault.h"
#include "rtc.h"
#include "cpu.h"
#include "gdt.h"
#include "ata.h"
#include "fat16.h"
#include "vfs.h"
#include "elf64.h"
#include "process_image.h"
#include "paging.h"
#include "user_space.h"
#include "game_input.h"
#include "capabilities.h"
#include "broker.h"
#include "app_storage.h"
#include "user_buffer.h"

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t requests_start[] = LIMINE_REQUESTS_START_MARKER;
__attribute__((used, section(".limine_requests")))
static volatile uint64_t base_revision[] = LIMINE_BASE_REVISION(6);
__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request fb_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID, .revision = 0
};
__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request nova_memmap_request={
    .id=LIMINE_MEMMAP_REQUEST_ID,.revision=0
};
__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request nova_hhdm_request={
    .id=LIMINE_HHDM_REQUEST_ID,.revision=0
};

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t requests_end[] = LIMINE_REQUESTS_END_MARKER;

static struct limine_framebuffer *fb;
static int screen = 1, player = 9, coin = 22, score = 0;
static int arcade_paused=0;
static struct nova_game_input nova_game_keys;
static const char *names[] = {"HOME","FILES","SYSTEM","ARCADE","HELP"};

static inline uint8_t inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}
static void idle(void) { for(;;) __asm__ volatile("pause"); }
static int X(int x){return (int)((int64_t)x * (int64_t)fb->width/1280);}
static int Y(int y){return (int)((int64_t)y * (int64_t)fb->height/800);}
static uint32_t encode(uint32_t rgb) {
    uint32_t r=(rgb>>16)&255,g=(rgb>>8)&255,b=rgb&255;
    return ((r*((1u<<fb->red_mask_size)-1)/255)<<fb->red_mask_shift)
        | ((g*((1u<<fb->green_mask_size)-1)/255)<<fb->green_mask_shift)
        | ((b*((1u<<fb->blue_mask_size)-1)/255)<<fb->blue_mask_shift);
}
static void rect(int x,int y,int w,int h,uint32_t rgb) {
    if(w<=0||h<=0)return;
    int x0=X(x),y0=Y(y),x1=X(x+w),y1=Y(y+h);
    if(x0<0)x0=0; if(y0<0)y0=0;
    if(x1>(int)fb->width)x1=(int)fb->width;
    if(y1>(int)fb->height)y1=(int)fb->height;
    uint32_t c=encode(rgb);
    for(int yy=y0;yy<y1;yy++){
        volatile uint32_t *row=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)yy*fb->pitch);
        for(int xx=x0;xx<x1;xx++)row[xx]=c;
    }
}

/* Anti-aliased Inter glyph rasterizer.
   Glyph bitmaps are generated during build from Ubuntu's OFL-licensed Inter.
   No Apple fonts or font files are embedded in the repository. */
static void color_pixel(int x,int y,uint32_t rgb,unsigned alpha){
    if(alpha==0)return;
    int x0=X(x),y0=Y(y),x1=X(x+1),y1=Y(y+1);
    if(x0<0)x0=0;if(y0<0)y0=0;
    if(x1>(int)fb->width)x1=(int)fb->width;
    if(y1>(int)fb->height)y1=(int)fb->height;
    if(x0>=x1||y0>=y1)return;
    uint32_t target=encode(rgb);
    if(alpha>=255){
        for(int py=y0;py<y1;py++){
            volatile uint32_t *line=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)py*fb->pitch);
            for(int px=x0;px<x1;px++)line[px]=target;
        }
        return;
    }
    uint32_t tr=(rgb>>16)&255,tg=(rgb>>8)&255,tb=rgb&255;
    const unsigned mr=(1u<<fb->red_mask_size)-1,mg=(1u<<fb->green_mask_size)-1,mb=(1u<<fb->blue_mask_size)-1;
    for(int py=y0;py<y1;py++){
        volatile uint32_t *line=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)py*fb->pitch);
        for(int px=x0;px<x1;px++){
            uint32_t v=line[px];
            uint32_t r=((v>>fb->red_mask_shift)&mr)*255/mr;
            uint32_t g=((v>>fb->green_mask_shift)&mg)*255/mg;
            uint32_t b=((v>>fb->blue_mask_shift)&mb)*255/mb;
            r=(r*(255-alpha)+tr*alpha)/255;
            g=(g*(255-alpha)+tg*alpha)/255;
            b=(b*(255-alpha)+tb*alpha)/255;
            line[px]=encode((r<<16)|(g<<8)|b);
        }
    }
}
static const uint8_t *font_advance_for(int size){
    return size==1?font_tiny_advance:size==2?font_regular_advance:font_title_advance;
}
static int font_height_for(int size){
    return size==1?FONT_TINY_H:size==2?FONT_REGULAR_H:FONT_TITLE_H;
}
static int font_width_for(int size){
    return size==1?FONT_TINY_W:size==2?FONT_REGULAR_W:FONT_TITLE_W;
}
static const uint8_t *font_bitmap_for(int size,int glyph){
    return size==1?font_tiny_data[glyph]:size==2?font_regular_data[glyph]:font_title_data[glyph];
}
static int text_width(const char *s,int size){
    const uint8_t *adv=font_advance_for(size);
    int width=0;
    for(;*s;s++){unsigned char c=(unsigned char)*s;if(c>=32&&c<127)width+=adv[c-32];}
    return width;
}
static void text(int x,int y,const char *s,int size,uint32_t color){
    const uint8_t *advance=font_advance_for(size);
    int gw=font_width_for(size), gh=font_height_for(size);
    for(;*s;s++){
        unsigned char c=(unsigned char)*s;
        if(c<32||c>126)continue;
        int glyph=c-32;
        const uint8_t *pixels=font_bitmap_for(size,glyph);
        for(int row=0;row<gh;row++){
            for(int col=0;col<gw;col++){
                int p=row*gw+col;
                uint8_t packed=pixels[p/2];
                unsigned alpha=((p&1)?(packed&15):(packed>>4))*17u;
                if(alpha)color_pixel(x+col,y+row,color,alpha);
            }
        }
        x+=advance[glyph];
    }
}
static void number(int x,int y,unsigned int n,int scale,uint32_t c){
    char tmp[12];int k=0;do{tmp[k++]=(char)('0'+n%10);n/=10;}while(n&&k<11);
    char buf[12];for(int i=0;i<k;i++)buf[i]=tmp[k-1-i];buf[k]=0;
    text(x,y,buf,scale,c);
}

static int night=0;
static char note[74]="HELLO FROM NOVA!";
static unsigned int note_length=16;
static const char *apps[]={"WELCOME","FINDER","NOTES","ARCADE","SETTINGS","ABOUT","TERMINAL"};
static int window_visible=1, file_open=-1, finder_page=0;
static uint64_t usable_memory_mb=0;
static uint64_t nova_heartbeats=0;
static uint32_t nova_last_free_pages=0;
static bool nova_pmm_test_ok=false;
static struct nova_fat16 nova_disk_fat16;
static struct nova_vfs nova_vfs_state={.disk=&nova_disk_fat16};
static struct nova_process_table nova_processes;
static struct nova_cap_registry nova_app_policy;
static struct nova_save_store nova_private_saves;
static const struct nova_broker_context nova_kernel_broker={
    .rights=&nova_app_policy,.processes=&nova_processes,.vfs=&nova_vfs_state,
    .saves=&nova_private_saves
};
/* OFFLINE: never activated via CR3. Missing all kernel mappings. */
static struct nova_user_space nova_user_spaces[NOVA_PROCESS_SLOTS];
/* Candidate privilege tables are validated at boot but deliberately NOT loaded.
 * RSP0 and IST remain zero until dedicated mapped kernel stacks exist. */
static struct nova_tss64 nova_kernel_tss;
static struct nova_gdt nova_kernel_gdt;
static struct nova_gdtr nova_kernel_gdtr;

static char shell_input[64]="";
static unsigned shell_len=0;
static char shell_output[3][100]={"NOVA SHELL 0.8","HELP FOR AVAILABLE COMMANDS",""};


static void circle(int cx,int cy,int rx,int ry,uint32_t color) {
    if(rx<=0||ry<=0)return;
    int y0=Y(cy-ry),y1=Y(cy+ry),x0=X(cx-rx),x1=X(cx+rx);
    int midx=(x0+x1)/2,midy=(y0+y1)/2;
    int halfx=(x1-x0)/2,halfy=(y1-y0)/2;
    if(halfx==0||halfy==0)return;
    int64_t a=(int64_t)halfx*halfx,b=(int64_t)halfy*halfy;
    uint32_t c=encode(color);
    for(int y=y0<0?0:y0;y<y1 && y<(int)fb->height;y++) {
        int64_t dy=y-midy;
        volatile uint32_t *line=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)y*fb->pitch);
        for(int x=x0<0?0:x0;x<x1 && x<(int)fb->width;x++) {
            int64_t dx=x-midx;
            if(dx*dx*b+dy*dy*a<=a*b)line[x]=c;
        }
    }
}

/* Flat-filled triangle primitive for the desktop's hand-drawn geometric art.
   Half-open edge tests avoid double-counting shared vertices. */
static void triangle(int x1,int y1,int x2,int y2,int x3,int y3,uint32_t color) {
    int min_y=y1<y2?(y1<y3?y1:y3):(y2<y3?y2:y3);
    int max_y=y1>y2?(y1>y3?y1:y3):(y2>y3?y2:y3);
    int vx[3]={x1,x2,x3},vy[3]={y1,y2,y3};
    for(int y=min_y;y<max_y;y++) {
        int intersections[3],count=0;
        for(int e=0;e<3;e++) {
            int n=(e+1)%3;
            int lo=vy[e]<vy[n]?vy[e]:vy[n];
            int hi=vy[e]>vy[n]?vy[e]:vy[n];
            if(y<lo||y>=hi)continue;
            intersections[count++]=vx[e]+(int)((int64_t)(vx[n]-vx[e])*(y-vy[e])/(vy[n]-vy[e]));
        }
        if(count<2)continue;
        if(intersections[0]>intersections[1]) {
            int swap=intersections[0];intersections[0]=intersections[1];intersections[1]=swap;
        }
        rect(intersections[0],y,intersections[1]-intersections[0]+1,1,color);
    }
}
static void roundrect(int x,int y,int w,int h,int r,uint32_t c) {
    if(r<=0){rect(x,y,w,h,c);return;}
    if(r>w/2)r=w/2;if(r>h/2)r=h/2;
    rect(x+r,y,w-2*r,h,c);
    rect(x,y+r,r,h-2*r,c);
    rect(x+w-r,y+r,r,h-2*r,c);
    circle(x+r,y+r,r,r,c);
    circle(x+w-r,y+r,r,r,c);
    circle(x+r,y+h-r,r,r,c);
    circle(x+w-r,y+h-r,r,r,c);
}
static uint32_t mix(uint32_t a,uint32_t b,int t,int steps){
    int ar=(int)((a>>16)&255),ag=(int)((a>>8)&255),ab=(int)(a&255);
    int br=(int)((b>>16)&255),bg=(int)((b>>8)&255),bb=(int)(b&255);
    return (uint32_t)((ar+(br-ar)*t/steps)<<16)| (uint32_t)((ag+(bg-ag)*t/steps)<<8)| (uint32_t)(ab+(bb-ab)*t/steps);
}

static void wallpaper(void){
    /* Original, flat-colour landscape: restrained charcoal, stone and fox-rust. */
    rect(0,0,1280,800,0x252B2D);
    circle(1000,245,142,142,0xC8794F);

    /* Angular ridgelines keep the desktop quiet and give windows clear contrast. */
    triangle(0,565,330,330,690,565,0x46534F);
    triangle(420,590,875,350,1280,590,0x626E62);
    triangle(0,650,390,475,790,650,0x35413D);
    triangle(560,650,1010,455,1280,600,0x3B4842);
    rect(0,650,1280,150,0x252B2D);

    /* A small fox mark sits in the landscape rather than repeating app-like tiles. */
    triangle(1010,625,1052,548,1092,625,0xD98A5A);
    triangle(1090,625,1132,548,1174,625,0xD98A5A);
    triangle(1020,603,1164,603,1092,704,0xD98A5A);
    triangle(1040,616,1092,654,1144,616,0xE8DCC8);
    triangle(1067,661,1092,680,1117,661,0x252B2D);
}
static void alpha_rect(int x,int y,int w,int h,uint32_t rgb,int a){
    if(a<=0)return; if(a>=255){rect(x,y,w,h,rgb);return;}
    int x0=X(x),y0=Y(y),x1=X(x+w),y1=Y(y+h);
    if(x0<0)x0=0;if(y0<0)y0=0;
    if(x1>(int)fb->width)x1=(int)fb->width;
    if(y1>(int)fb->height)y1=(int)fb->height;
    int cr=(rgb>>16)&255,cg=(rgb>>8)&255,cb=rgb&255;
    unsigned mr=(1u<<fb->red_mask_size)-1,mg=(1u<<fb->green_mask_size)-1,mb=(1u<<fb->blue_mask_size)-1;
    if(!mr||!mg||!mb)return;
    for(int yy=y0;yy<y1;yy++){
        volatile uint32_t *line=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)yy*fb->pitch);
        for(int xx=x0;xx<x1;xx++){
            uint32_t v=line[xx];
            int r=((v>>fb->red_mask_shift)&mr)*255/(int)mr;
            int g=((v>>fb->green_mask_shift)&mg)*255/(int)mg;
            int b=((v>>fb->blue_mask_shift)&mb)*255/(int)mb;
            r=(r*(255-a)+cr*a)/255;
            g=(g*(255-a)+cg*a)/255;
            b=(b*(255-a)+cb*a)/255;
            line[xx]=encode(((uint32_t)r<<16)|((uint32_t)g<<8)|(uint32_t)b);
        }
    }
}
static void shadow(int x,int y,int w,int h,int rad){
    for(int i=15;i>1;i-=3)
        roundrect(x-i/2,y+i/2,w+i,h+i,rad+i/2,night?0x233052:0x5B658D);
}
static void bar(void){
    /* Compact macOS-inspired menu bar with a distinct NOVA identity. */
    alpha_rect(0,0,1280,36,night?0x101426:0xFFFFFF,night?226:208);
    rect(0,36,1280,1,night?0x3B4268:0xDDE3F0);
    roundrect(20,6,24,24,8,night?0x7465C8:0x526FC0);
    circle(32,18,8,8,0xE8E9FF);
    text(27,12,"N",2,0x514B91);
    text(54,13,"NOVA",2,night?0xF0F1FF:0x283858);
    rect(111,10,1,17,night?0x4A5277:0xDCE2EF);
    text(127,13,screen==1?"Finder":apps[screen],2,night?0xD5DDF6:0x53627E);
    text(236,16,"File     Edit     View     Go     Window     Help",1,night?0xBFC9E5:0x53627E);
    /* Minimal system indicators. */
    circle(1045,14,11,9,night?0xE3E8FA:0x405978);
    circle(1045,13,7,6,night?0x263052:0xEAF0F9);
    circle(1045,16,3,3,night?0xE3E8FA:0x405978);
    roundrect(1072,10,27,13,3,night?0xE9EFF9:0x395873);
    rect(1100,14,3,5,night?0xE9EFF9:0x395873);
    rect(1075,13,21,7,night?0x435674:0xE9EFF9);
    char clock[20];
    if(nova_clock_string(clock))
        text(1120,14,clock+11,1,night?0xFFFFFF:0x28374D);
    else text(1120,14,"CLOCK N/A",1,night?0xFFFFFF:0x28374D);
}


static void appicon(int x,int y,int i,int selected){
    static const uint32_t cols[]={0x607FC8,0x477FAF,0xB18B54,0x7568B7,0x647A9E,0x566FAD,0x3D465B};
    int w=58;
    /* Unified indigo tile language; app glyphs remain individually recognizable. */
    roundrect(x+2,y+5,w,w,14,night?0x141A30:0x8995B3);
    roundrect(x,y,w,w,14,night?0x343B62:0xD8E0F0);
    roundrect(x+1,y+1,w-2,w-2,13,cols[i]);
    if(i==0){
        circle(x+29,y+28,20,20,0xEDF2FF);
        text(x+23,y+18,"N",3,0x596DB5);
    }else if(i==1){
        roundrect(x+9,y+9,40,40,9,0xF0F5FF);
        rect(x+9,y+9,20,40,0xA6D1F2);
        rect(x+28,y+18,2,17,0x3A77AA);
        rect(x+19,y+20,3,6,0x3A77AA);
        rect(x+38,y+20,3,6,0x3A77AA);
        rect(x+20,y+37,18,2,0x3A77AA);
    }else if(i==2){
        roundrect(x+12,y+10,34,39,5,0xFFFCF2);
        rect(x+12,y+10,34,12,0xFFE18E);
        for(int t=0;t<3;t++)rect(x+18,y+28+t*7,22,2,0xBFC0C6);
    }else if(i==3){
        roundrect(x+8,y+17,42,29,11,0xF2ECFF);
        rect(x+20,y+24,5,16,0x8173C8);
        rect(x+15,y+29,16,5,0x8173C8);
        circle(x+40,y+26,4,4,0xE86B9C);
        circle(x+35,y+36,4,4,0x81D5AE);
    }else if(i==4){
        circle(x+29,y+29,20,20,0xF5F8FB);
        circle(x+29,y+29,14,14,0x8993AA);
        circle(x+29,y+29,8,8,0xDFE6F1);
    }else if(i==5){
        circle(x+29,y+29,19,19,0xF4F6FF);
        text(x+24,y+20,"I",3,0x526C9A);
    }else{
        roundrect(x+10,y+14,38,30,6,0xE8EDF5);
        rect(x+10,y+22,38,2,0x8A9AB4);
        circle(x+17,y+18,2,2,0xE96C69);
        circle(x+24,y+18,2,2,0xE7B85B);
        circle(x+31,y+18,2,2,0x65B987);
        text(x+18,y+29,">_",1,0x34435B);
    }
    if(selected){
        roundrect(x+22,y+67,14,3,2,night?0xD8D9FF:0x475D99);
    }
}
static void dock(void){
    shadow(311,692,660,88,22);
    roundrect(307,688,665,96,23,night?0x8B8DB9:0x9DA8D1);
    roundrect(313,693,653,85,20,night?0x2D3559:0xE4E9FA);
    alpha_rect(313,694,653,83,night?0xCBD5EF:0xFFFFFF,night?60:82);
    /* Fine glass rim and top reflection keep the Dock distinct from the desktop. */
    roundrect(313,693,653,85,20,night?0x596487:0xC8D2E7);
    roundrect(315,695,649,81,18,night?0x2D3559:0xE4E9FA);
    alpha_rect(316,696,647,79,night?0xCBD5EF:0xFFFFFF,night?60:82);
    rect(326,695,627,2,night?0x66709A:0xFFFFFF);
    for(int i=0;i<7;i++)appicon(354+i*82,704,i,i==screen);
    /* Separate the command-line utility from the everyday app group. */
    rect(835,710,1,51,night?0x687493:0xB7C1D5);
    rect(836,710,1,51,night?0x202A46:0xFFFFFF);
}


static void deskicon(int x,int y,int i,const char *label){
    appicon(x,y,i,0);
    roundrect(x-12,y+69,85,16,4,night?0x243A68:0x536B99);
    text(x-2,y+73,label,1,0xFFFFFF);
}

static uint32_t ink(void){return night?0xE8ECFA:0x24334E;}
static uint32_t sub(void){return night?0xAEBEDA:0x657695;}
static uint32_t panel(void){return night?0x212B42:0xFFFFFF;}

static void window_draw(void){
    shadow(159,78,944,552,15);
    roundrect(156,76,947,558,17,night?0x242B45:0xFFFFFF);
    roundrect(156,76,947,58,17,night?0x343C58:0xF7F8FC);
    rect(156,110,947,25,night?0x343C58:0xF7F8FC);
    circle(181,99,7,7,0xFF5F58);
    circle(204,99,7,7,0xFEBE2E);
    circle(227,99,7,7,0x29C840);
    text(480,99,apps[screen],2,night?0xEDF3FF:0x273248);
    rect(156,134,947,1,night?0x454D68:0xE4E9F0);
    rect(156,135,208,499,night?0x2E354C:0xE8EBF4);
    // Sidebar: grouped app shortcuts plus the real in-memory location.
    text(175,155,"FAVORITES",1,night?0x9DACCA:0x929BAB);
    const char *nav[]={"WELCOME","FINDER","NOTES","ARCADE","SETTINGS","ABOUT"};
    static const uint32_t hue[]={0x7F9FE6,0x57A8F1,0xE9B85A,0x9788E6,0x94ABC7,0x7A95C6};
    for(int i=0;i<6;i++){
        int y=181+i*57;
        if(screen==i)roundrect(164,y-7,193,39,9,night?0x4B5975:0xD0D6E3);
        circle(183,y+11,9,9,hue[i]);
        text(179,y+7,i==3?"+":" ",1,0xFFFFFF);
        text(205,y+8,nav[i],1,screen==i?(night?0xFFFFFF:0x253451):(night?0xCFD6E8:0x5A6376));
    }
    text(174,526,"LOCATIONS",1,night?0x9DACCA:0x929BAB);
    roundrect(171,541,13,11,3,night?0x6F9BD4:0x6C9EDB);
    rect(173,538,7,5,night?0x8DB7EA:0x8BB9EB);
    text(198,542,"RAM DISK",1,night?0xD9E0F2:0x53627E);
    text(198,555,"VOLATILE",1,night?0x9DACCA:0x929BAB);
    text(174,583,"UTILITIES",1,night?0x9DACCA:0x929BAB);
    circle(181,611,6,6,0x6AA6EC);
    text(198,608,"TERMINAL  [7]",1,night?0xD9E0F2:0x6A7488);
    // Toolbar: distinct navigation controls, location breadcrumb and search field.
    rect(364,135,1,499,night?0x47536D:0xDBE0EB);
    rect(365,135,738,42,night?0x292F49:0xFDFEFF);
    roundrect(382,142,34,28,7,night?0x3B4862:0xEDF0F6);
    roundrect(421,142,34,28,7,night?0x3B4862:0xEDF0F6);
    text(394,149,"<",2,night?0xD5DFF2:0x52627C);
    text(433,149,">",2,night?0xD5DFF2:0x52627C);
    roundrect(469,142,331,28,8,night?0x343E59:0xF0F3F8);
    text(484,153,screen==1?"HOME  /  RAM DISK":"WORKSPACE",1,night?0xD5DFF2:0x52627C);
    roundrect(828,142,249,28,9,night?0x3B4862:0xEDF0F6);
    circle(847,156,6,6,night?0xB4C0D1:0x8B9BAB);
    text(864,153,screen==1?"Search files":"Search",1,night?0xB4C0D1:0x8B9BAB);
    rect(365,177,738,1,night?0x47536D:0xEFF1F7);
}
static void file_icon(int x,int y){
    /* Finder-style document tile for the RAM-backed virtual files. */
    roundrect(x+3,y+4,54,64,7,night?0x151E31:0xD5DCE9);
    roundrect(x,y,54,64,7,night?0xE1E8F5:0xFFFFFF);
    rect(x+1,y+8,52,3,night?0x758EC5:0x6E91D4);
    rect(x+10,y+21,34,2,night?0x8998B5:0xB9C4D5);
    rect(x+10,y+29,29,2,night?0x8998B5:0xB9C4D5);
    rect(x+10,y+37,34,2,night?0x8998B5:0xB9C4D5);
    roundrect(x+10,y+46,24,11,4,night?0x3D5688:0xE7EFFB);
    text(x+15,y+48,"TXT",1,night?0xE4ECFC:0x496A9F);
}
static void app_content(void){
    uint32_t fg=ink(),secondary=sub();
    uint32_t pale=night?0x323E59:0xF3F6FB;
    if(screen==1){
        text(397,194,"Browse Files",2,fg);
        text(397,229,"HOME   /   RAM DISK   -   VOLATILE STORAGE",1,secondary);
        rect(394,253,678,1,night?0x3D4661:0xE8ECF2);
        if(file_open<0){
            for(int index=0;index<8;index++){
                int slot=nova_file_slot_by_ordinal((size_t)(finder_page*8+index));
                if(slot<0)continue;
                int x=400+(index%4)*165, y=266+(index/4)*119;
                roundrect(x,y,153,114,13,pale);
                file_icon(x+49,y+7);
                text(x+9,y+88,nova_files[slot].name,1,fg);
                text(x+9,y+101,"RAM FILE",1,secondary);
            }
            text(408,533,"PAGE",1,secondary);
            number(449,532,(unsigned)(finder_page+1),1,fg);
            roundrect(875,518,83,34,9,pale);
            text(894,526,"PREV",1,fg);            roundrect(966,518,89,34,9,pale);
            text(989,526,"NEXT",1,fg);
        }else{
            roundrect(406,265,88,31,8,pale);
            text(419,275,"< BACK",1,night?0xD4E5FF:0x427BC6);
            text(514,276,"QUICK LOOK",1,secondary);
            text(408,318,nova_files[file_open].name,2,fg);
            text(408,341,"RAM DISK  /  VOLATILE FILE",1,secondary);
            rect(406,356,654,1,night?0x3D4661:0xE8ECF2);
            roundrect(406,367,654,148,12,pale);
            roundrect(424,380,618,118,8,night?0x1B2439:0xFFFFFF);
            rect(424,380,618,3,night?0x6E8DCB:0x84A8E8);
            text(444,397,"FILE CONTENT",1,secondary);
            rect(444,416,578,1,night?0x424F69:0xE7EBF2);
            text(444,433,nova_files[file_open].data,1,fg);
            text(408,541,"FILES ONLY EXIST IN RAM. REBOOT ERASES CHANGES.",1,secondary);
        }
        roundrect(396,571,672,36,9,pale);
        text(410,581,"FILES:",1,secondary);
        number(463,579,(unsigned)nova_file_count(),1,fg);
        text(499,581,"/ 12     IN-MEMORY VFS   -   NO DISK WRITES",1,secondary);
    }else if(screen==0){
        text(402,197,"Welcome back.",3,fg);
        text(405,240,"Your personal workspace. Built from scratch.",1,secondary);
        roundrect(395,272,670,131,19,night?0x39547E:0xDBE9FC);
        roundrect(418,294,65,65,14,0x6090E6);
        circle(450,325,21,21,0xE8F2FF);
        text(443,314,"N",3,0x648ECA);
        text(507,299,"NOVA OS",3,night?0xFFFFFF:0x2D4F9A);
        text(510,354,"Simple desktop. Safety first. Gaming later.",1,night?0xD2DFF9:0x637BA4);
        roundrect(396,421,321,139,16,pale);
        roundrect(736,421,329,139,16,pale);
        text(420,446,"Finder",2,fg);
        text(420,483,"Explore NOVA's desktop.",1,secondary);
        text(420,507,"Press 2 to open.",1,secondary);
        text(759,446,"Arcade",2,fg);
        text(759,483,"Collect the golden tile.",1,secondary);
        text(759,507,"Press 4 to play.",1,secondary);
        text(401,572,"SHORTCUTS: ESC HOME   1-7 OPEN APPS   T THEME",1,secondary);
        text(401,590,"PROTOTYPE  -  NOT READY TO REPLACE WINDOWS",1,night?0xE8B2C3:0xAE5772);
    }else if(screen==2){
        text(398,197,"NOTES",2,fg);
        text(399,232,"A little space for your thoughts.",1,secondary);
        roundrect(396,263,670,330,13,night?0x463F37:0xFFFBF1);
        rect(396,263,670,19,night?0x9B804B:0xF5DC89);
        text(419,298,"UNTITLED",2,night?0xFAE3A6:0x87734E);
        rect(416,329,628,1,night?0x7A715E:0xE8DCC7);
        text(416,355,note,2,night?0xF8ECD4:0x554E45);
        int caret=416+text_width(note,2);
        if(caret>1030)caret=1030;
        rect(caret,374,2,18,night?0xF7E1AF:0xB18F60);
        text(402,607,"AUTO-SAVED TO NOTES.TXT IN RAM  -  ERASED ON REBOOT",1,secondary);
    }else if(screen==3){
        text(401,191,"ARCADE",3,fg);
        text(402,231,"WASD / ARROWS TO MOVE  -  P TO PAUSE",1,secondary);
        roundrect(393,257,679,338,16,pale);
        for(int i=0;i<48;i++){
            int x=429+(i%8)*78, y=272+(i/8)*48;
            roundrect(x,y,69,41,9,i==player?0x607EE3:(i==coin?0xE6B75C:(night?0x4B5976:0xD9E5F7)));
            if(i==player)roundrect(x+24,y+10,21,21,6,0xF3F6FF);
            if(i==coin)circle(x+34,y+20,11,11,0xFFF3C4);
        }
        if(arcade_paused)text(741,610,"PAUSED - PRESS P",1,fg);
        text(409,610,"SCORE:",1,fg);
        number(462,607,(unsigned int)score,2,night?0xF4D38A:0x5275B9);
    }else if(screen==4){
        text(399,192,"SYSTEM SETTINGS",2,fg);
        text(400,233,"Customize the way NOVA looks.",1,secondary);
        roundrect(396,264,672,327,17,pale);
        text(419,290,"APPEARANCE",2,fg);
        roundrect(423,336,297,172,14,night?0x252F49:0xE2EDFC);
        roundrect(742,336,297,172,14,night?0x353D65:0x252F49);
        circle(614,421,88,73,0xA4B9E9);
        circle(940,418,88,73,0x7562AF);
        text(437,480,"LIGHT",1,night?0xAEBEDA:0x3C588B);
        text(757,480,"DARK",1,night?0xEDF1FF:0xAEBEDA);
        if(!night){
            roundrect(437,493,104,20,7,0x526FC0);
            text(448,499,"ACTIVE THEME",1,0xFFFFFF);
        }else{
            roundrect(757,493,104,20,7,0x7562AF);
            text(768,499,"ACTIVE THEME",1,0xFFFFFF);
        }
        text(421,551,night?"CURRENT: DARK MODE":"CURRENT: LIGHT MODE",1,fg);
        text(421,575,"Press T or select a preview to switch.",1,secondary);
    }else if(screen==5){
        text(398,191,"ABOUT THIS NOVA",2,fg);
        text(399,230,"NOVA OS 0.1  -  INDEPENDENT OS PROJECT",1,secondary);
        roundrect(396,260,673,327,17,pale);
        roundrect(422,293,74,74,17,0x5B8BE0);
        circle(459,330,24,24,0xE5F0FE);
        text(449,318,"N",4,0x5787CB);
        text(519,297,"NOVA OS",3,fg);
        text(522,352,"NATIVE DEVELOPMENT  -  X86-64",1,secondary);
        rect(423,403,613,1,night?0x53617B:0xD6DEED);
        text(423,430,"KERNEL         NOVA NATIVE",1,fg);
        text(423,457,"SECURITY       IN DEVELOPMENT",1,fg);
        text(423,484,"GAMING         ARCADE ONLY",1,fg);
        text(423,511,"INPUT          KEYBOARD + PS2 MOUSE",1,fg);
        text(423,550,"Usable RAM (MB):",1,secondary);
        number(580,548,(unsigned)usable_memory_mb,1,fg);
        text(650,550,"PCI devices:",1,secondary);
        number(758,548,(unsigned)nova_pci.devices,1,fg);
        text(423,579,"SCHEDULER HEARTBEATS:",1,secondary);
        number(590,577,(unsigned)nova_heartbeats,1,fg);
        text(650,579,"FREE RAM PAGES:",1,secondary);
        number(758,577,(unsigned)nova_last_free_pages,1,fg);
        text(405,608,"EXPERIMENTAL VM KERNEL - NOT READY FOR DAILY USE",1,secondary);

    }else if(screen==6){
        text(402,192,"TERMINAL",3,fg);
        text(402,236,"A tiny command interpreter running in kernel mode.",1,secondary);
        roundrect(398,262,668,324,15,night?0x101823:0x202C40);
        text(416,283,"NOVA NATIVE TERMINAL 0.5",1,0x7DE2AB);
        text(417,337,shell_output[0],1,0xE3EDF9);
        text(417,375,shell_output[1],1,0xE3EDF9);
        text(417,413,shell_output[2],1,0xE3EDF9);
        text(418,477,">",2,0x6FE7AC);
        text(446,477,shell_input,2,0xE1EEFA);
        text(406,608,"PSTAGE  PBROKER  PBUF  PDROP  (OFFLINE)",1,secondary);
        if(nova_file_equal(shell_output[2],"RAM DETECTED (MIB):"))number(645,412,(unsigned)usable_memory_mb,1,0xA5E4B9);
    }
}

static void desktop(void){
    wallpaper();
    deskicon(1166,92,1,"FILES");
    deskicon(1166,214,2,"NOTES");
    deskicon(1166,336,3,"ARCADE");
    bar();
    if(window_visible){window_draw();app_content();}
    dock();
}
static char letter(uint8_t sc){
    static const char keys[128]={
        [0x10]='Q',[0x11]='W',[0x12]='E',[0x13]='R',[0x14]='T',[0x15]='Y',[0x16]='U',[0x17]='I',[0x18]='O',[0x19]='P',
        [0x1E]='A',[0x1F]='S',[0x20]='D',[0x21]='F',[0x22]='G',[0x23]='H',[0x24]='J',[0x25]='K',[0x26]='L',
        [0x2C]='Z',[0x2D]='X',[0x2E]='C',[0x2F]='V',[0x30]='B',[0x31]='N',[0x32]='M',
        [0x39]=' ',[0x02]='1',[0x03]='2',[0x04]='3',[0x05]='4',
        [0x06]='5',[0x07]='6',[0x08]='7',[0x09]='8',[0x0A]='9',[0x0B]='0',
        [0x34]='.',[0x35]='/',[0x0C]='-'
    };
    return sc<128?keys[sc]:0;
}
static int cursor_drawn=0;
static void cursor_paint(void);
static void redraw(void){cursor_drawn=0;desktop();cursor_paint();}
static void move(int dx,int dy){
    int x=player%8+dx,y=player/8+dy;
    if(x<0)x=7;if(x>=8)x=0;if(y<0)y=5;if(y>=6)y=0;
    player=y*8+x;
    if(player==coin){score++;coin=(coin+13)%48;if(coin==player)coin=(coin+7)%48;}
}

static void serial_out(uint16_t p,uint8_t b){__asm__ volatile("outb %0,%1"::"a"(b),"Nd"(p));}
static void serial_init(void){
    serial_out(0x3F9,0x00);
    serial_out(0x3FB,0x80);
    serial_out(0x3F8,0x03);
    serial_out(0x3F9,0x00);
    serial_out(0x3FB,0x03);
    serial_out(0x3FA,0xC7);
    serial_out(0x3FC,0x0B);
}
static void serial_log(const char *s){
    for(;*s;s++){
        for(int i=0;i<20000 && !(inb(0x3FD)&0x20);i++){}
        serial_out(0x3F8,(uint8_t)*s);
    }
}
#define CURSOR_W 16
#define CURSOR_H 23
static uint32_t cursor_under[CURSOR_W*CURSOR_H];
static int cursor_x=0,cursor_y=0;
static void cursor_hide(void){
    if(!cursor_drawn)return;
    for(int yy=0;yy<CURSOR_H;yy++){
        int py=cursor_y+yy;
        if(py<0||py>=(int)fb->height)continue;
        volatile uint32_t *row=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)py*fb->pitch);
        for(int xx=0;xx<CURSOR_W;xx++){
            int px=cursor_x+xx;
            if(px>=0&&px<(int)fb->width)row[px]=cursor_under[yy*CURSOR_W+xx];
        }
    }
    cursor_drawn=0;
}
static void cursor_paint(void){
    cursor_x=X(mouse.x);
    cursor_y=Y(mouse.y);
    for(int yy=0;yy<CURSOR_H;yy++){
        int py=cursor_y+yy;
        if(py<0||py>=(int)fb->height)continue;
        volatile uint32_t *row=(volatile uint32_t*)((volatile uint8_t*)fb->address+(size_t)py*fb->pitch);
        for(int xx=0;xx<CURSOR_W;xx++){
            int px=cursor_x+xx;
            if(px<0||px>=(int)fb->width)continue;
            uint32_t old=row[px];
            cursor_under[yy*CURSOR_W+xx]=old;
            int inside=(yy<17 && xx<=yy/2 && xx<=11) ||
                       (yy>=13 && yy<23 && xx>=5 && xx<=8 && yy<=xx+14);
            if(inside){
                int edge=(xx==0 || xx==yy/2 || yy==0 || yy==16);
                row[px]=encode(edge?0x182235:0xFFFFFF);
            }
        }
    }
    cursor_drawn=1;
}
static void shell_copy(char *dest,size_t cap,const char *src){
    size_t i=0;
    for(;src[i]&&i+1<cap;i++)dest[i]=src[i];
    dest[i]=0;
}
static void shell_result(const char *message){
    shell_copy(shell_output[0],sizeof(shell_output[0]),shell_output[1]);
    shell_copy(shell_output[1],sizeof(shell_output[1]),shell_output[2]);
    shell_copy(shell_output[2],sizeof(shell_output[2]),message);
}

static void nova_job_heartbeat(void){nova_heartbeats++;}
static void nova_job_memory_poll(void){nova_last_free_pages=nova_free_pages();}
static void nova_job_file_health(void){
    // Keep the RAM-only NOTES.TXT file size consistent with its note editor.
    struct nova_file *f=nova_file_find("NOTES.TXT");
    if(f && f->size>=sizeof(f->data))f->size=sizeof(f->data)-1;
}
static void nova_append_uint(char *s,size_t capacity,uint64_t value){
    size_t len=0;
    while(len<capacity && s[len])len++;
    char tmp[24];size_t count=0;
    do{tmp[count++]=(char)('0'+value%10);value/=10;}while(value&&count<sizeof(tmp));
    while(count>0 && len+1<capacity)s[len++]=tmp[--count];
    if(len<capacity)s[len]=0;
}
static void nova_append_text(char *s,size_t capacity,const char *part){
    size_t at=0;
    while(at<capacity && s[at])at++;
    for(size_t i=0;part[i]&&at+1<capacity;i++)s[at++]=part[i];
    if(at<capacity)s[at]=0;
}
static void nova_show_metric(const char *prefix,uint64_t value,const char *suffix,
                             uint64_t other){
    char line[100]="";
    nova_append_text(line,sizeof(line),prefix);
    nova_append_uint(line,sizeof(line),value);
    if(suffix){nova_append_text(line,sizeof(line),suffix);nova_append_uint(line,sizeof(line),other);}
    shell_result(line);
}
/* Adapter deliberately exposes only reads; no disk-write API exists. */
static bool nova_disk_sector_read(void *context,uint32_t lba,uint8_t out[512]){
    (void)context;
    return nova_ata_read_sector(lba,out);
}
/* VFS-backed read-only ELF inspection. This never executes the file. */
struct nova_elf_path { const struct nova_vfs *vfs; const char *path; };
static bool nova_elf_from_vfs(void *context,uint64_t off,
                              uint8_t *data,size_t len){
    struct nova_elf_path *source=(struct nova_elf_path*)context;
    if(!source||!source->vfs||!source->path||off>SIZE_MAX)return false;
    return nova_vfs_read(source->vfs,source->path,(size_t)off,data,len);
}
static enum nova_elf_result nova_elf_check_path(const char *path,
                                                struct nova_elf_info *info){
    uint32_t size=0;bool readonly=false;
    if(!nova_vfs_size(&nova_vfs_state,path,&size,&readonly))
        return NOVA_ELF_IO_ERROR;
    struct nova_elf_path reader={.vfs=&nova_vfs_state,.path=path};
    return nova_elf64_probe(nova_elf_from_vfs,&reader,size,info);
}

/* Staged images, offline page tables and stacks are kernel-only data.
 * The global PMM role ledger prevents cross-class release or reinterpretation.
 * No ring-3 program execution or hardware isolation is implemented. */
/* Image frames retain allocation-time PMM generations in their staged
 * descriptors. Pointer-only frees are intentionally not used for images. */
static bool nova_image_ticket_allocate(void *ctx,uint64_t owner,
                                       void **frame,uint64_t *generation){
    (void)ctx;
    if(!frame||!generation)return false;
    *frame=NULL;*generation=0;
    struct nova_frame_ticket ticket={0};
    if(!nova_page_alloc_owned_ticket(NOVA_FRAME_IMAGE,owner,&ticket))return false;
    *frame=ticket.frame;
    *generation=ticket.generation;
    return true;
}
static bool nova_image_ticket_physical(void *ctx,uint64_t owner,
                                       const void *frame,uint64_t generation,
                                       uint64_t *out){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=(void *)frame,.generation=generation,.role=NOVA_FRAME_IMAGE,
        .owner=owner
    };
    return nova_pmm_physical_ticket(&ticket,out);
}
static bool nova_image_ticket_release(void *ctx,uint64_t owner,void *frame,
                                      uint64_t generation){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=frame,.generation=generation,.role=NOVA_FRAME_IMAGE,
        .owner=owner
    };
    return nova_page_free_ticket(&ticket);
}
static const struct nova_process_guard_ops nova_image_guard_ops={
    .allocate_owned=nova_image_ticket_allocate,
    .physical_owned=nova_image_ticket_physical,
    .release_owned=nova_image_ticket_release
};
static bool nova_process_page_phys(void *ctx,const void *page,uint64_t *out){
    (void)ctx;return nova_pmm_physical_role(page,NOVA_FRAME_IMAGE,out);
}
static void *nova_table_page_allocate(void *ctx){
    (void)ctx;return nova_page_alloc_role(NOVA_FRAME_PAGE_TABLE);
}
static void nova_table_page_release(void *ctx,void *page){
    (void)ctx;(void)nova_page_free_role(page,NOVA_FRAME_PAGE_TABLE);
}
static bool nova_table_page_phys(void *ctx,const void *page,uint64_t *out){
    (void)ctx;return nova_pmm_physical_role(page,NOVA_FRAME_PAGE_TABLE,out);
}
static bool nova_table_ticket_allocate(void *ctx,void **frame,
                                       uint64_t *generation){
    (void)ctx;
    if(!frame||!generation)return false;
    *frame=NULL;*generation=0;
    struct nova_frame_ticket ticket={0};
    if(!nova_page_alloc_ticket(NOVA_FRAME_PAGE_TABLE,&ticket))return false;
    *frame=ticket.frame;*generation=ticket.generation;
    return true;
}
static bool nova_table_ticket_physical(void *ctx,const void *frame,
                                       uint64_t generation,uint64_t *out){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=(void *)frame,.generation=generation,.role=NOVA_FRAME_PAGE_TABLE
    };
    return nova_pmm_physical_ticket(&ticket,out);
}
static bool nova_table_ticket_release(void *ctx,void *frame,
                                      uint64_t generation){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=frame,.generation=generation,.role=NOVA_FRAME_PAGE_TABLE
    };
    return nova_page_free_ticket(&ticket);
}
/* Owner-aware table callbacks are required for every owned staged image.
 * The PMM validates owner + role + original generation on every access. */
static bool nova_table_owned_ticket_allocate(void *ctx,uint64_t owner,
                                             void **frame,uint64_t *generation){
    (void)ctx;
    if(!frame||!generation)return false;
    *frame=NULL;*generation=0;
    struct nova_frame_ticket ticket={0};
    if(!nova_page_alloc_owned_ticket(NOVA_FRAME_PAGE_TABLE,owner,&ticket))
        return false;
    *frame=ticket.frame;*generation=ticket.generation;
    return true;
}
static bool nova_table_owned_ticket_physical(void *ctx,uint64_t owner,
        const void *frame,uint64_t generation,uint64_t *out){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=(void *)frame,.generation=generation,
        .role=NOVA_FRAME_PAGE_TABLE,.owner=owner
    };
    return nova_pmm_physical_ticket(&ticket,out);
}
static bool nova_table_owned_ticket_release(void *ctx,uint64_t owner,
                                           void *frame,uint64_t generation){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=frame,.generation=generation,
        .role=NOVA_FRAME_PAGE_TABLE,.owner=owner
    };
    return nova_page_free_ticket(&ticket);
}
static void *nova_stack_page_allocate(void *ctx){
    (void)ctx;return nova_page_alloc_role(NOVA_FRAME_STACK);
}
static void nova_stack_page_release(void *ctx,void *page){
    (void)ctx;(void)nova_page_free_role(page,NOVA_FRAME_STACK);
}
static bool nova_stack_page_phys(void *ctx,const void *page,uint64_t *out){
    (void)ctx;return nova_pmm_physical_role(page,NOVA_FRAME_STACK,out);
}
static bool nova_stack_ticket_allocate(void *ctx,void **frame,
                                       uint64_t *generation){
    (void)ctx;
    if(!frame||!generation)return false;
    *frame=NULL;*generation=0;
    struct nova_frame_ticket ticket={0};
    if(!nova_page_alloc_ticket(NOVA_FRAME_STACK,&ticket))return false;
    *frame=ticket.frame;*generation=ticket.generation;
    return true;
}
static bool nova_stack_ticket_physical(void *ctx,const void *frame,
                                       uint64_t generation,uint64_t *out){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=(void *)frame,.generation=generation,.role=NOVA_FRAME_STACK
    };
    return nova_pmm_physical_ticket(&ticket,out);
}
static bool nova_stack_ticket_release(void *ctx,void *frame,
                                      uint64_t generation){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=frame,.generation=generation,.role=NOVA_FRAME_STACK
    };
    return nova_page_free_ticket(&ticket);
}
/* Trusted owner-bound stack tickets for offline staged images. */
static bool nova_stack_owned_ticket_allocate(void *ctx,uint64_t owner,
                                             void **frame,uint64_t *generation){
    (void)ctx;
    if(!frame||!generation)return false;
    *frame=NULL;*generation=0;    struct nova_frame_ticket ticket={0};
    if(!nova_page_alloc_owned_ticket(NOVA_FRAME_STACK,owner,&ticket))return false;
    *frame=ticket.frame;*generation=ticket.generation;
    return true;
}
static bool nova_stack_owned_ticket_physical(void *ctx,uint64_t owner,
        const void *frame,uint64_t generation,uint64_t *out){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=(void *)frame,.generation=generation,
        .role=NOVA_FRAME_STACK,.owner=owner};
    return nova_pmm_physical_ticket(&ticket,out);
}
static bool nova_stack_owned_ticket_release(void *ctx,uint64_t owner,
                                           void *frame,uint64_t generation){
    (void)ctx;
    struct nova_frame_ticket ticket={
        .frame=frame,.generation=generation,
        .role=NOVA_FRAME_STACK,.owner=owner};
    return nova_page_free_ticket(&ticket);
}
static const struct nova_pt_ops nova_user_pt_ops={
    .context=NULL,
    .allocate=nova_table_page_allocate,
    .release=nova_table_page_release,
    .physical_address=nova_process_page_phys,
    .image_ticket_physical_address=nova_image_ticket_physical,
    .table_physical_address=nova_table_page_phys,
    .table_ticket_allocate=nova_table_ticket_allocate,
    .table_ticket_physical_address=nova_table_ticket_physical,
    .table_ticket_release=nova_table_ticket_release,
    .table_owned_ticket_allocate=nova_table_owned_ticket_allocate,
    .table_owned_ticket_physical_address=nova_table_owned_ticket_physical,
    .table_owned_ticket_release=nova_table_owned_ticket_release,
    .stack_allocate=nova_stack_page_allocate,
    .stack_release=nova_stack_page_release,
    .stack_physical_address=nova_stack_page_phys,
    .stack_ticket_allocate=nova_stack_ticket_allocate,
    .stack_ticket_physical_address=nova_stack_ticket_physical,
    .stack_ticket_release=nova_stack_ticket_release,
    .stack_owned_ticket_allocate=nova_stack_owned_ticket_allocate,
    .stack_owned_ticket_physical_address=nova_stack_owned_ticket_physical,
    .stack_owned_ticket_release=nova_stack_owned_ticket_release
};
static size_t nova_process_index(const struct nova_process_image *image){
    return (size_t)(image-&nova_processes.slots[0]);
}
static uint32_t nova_pid_parse(const char *str){
    if(!str||!*str)return 0;
    uint32_t result=0;
    for(;*str;str++){
        if(*str<'0'||*str>'9')return 0;
        uint32_t d=(uint32_t)(*str-'0');
        if(result>(UINT32_MAX-d)/10u)return 0;
        result=result*10u+d;
    }
    return result;
}

static bool nova_retire_owner_callback(void *ctx,uint64_t owner){
    (void)ctx;
    return nova_owner_retire(owner);
}
static bool nova_retry_pending_stage_rollbacks(void){
    for(uint32_t i=0;i<NOVA_PROCESS_SLOTS;i++){
        if(!nova_processes.slots[i].rollback_pending)continue;
        if(!nova_process_retry_stage_rollback(
               &nova_processes,i,NULL,nova_process_page_phys,
               &nova_image_guard_ops,nova_retire_owner_callback,NULL))
            return false;
    }
    return true;
}
/* One guarded teardown path for PDROP and setup rollback. Never retire an
 * owner while stack/table frames remain, and retain a retryable tombstone if
 * retirement fails after the last image frame was released. */
static bool nova_drop_staged_process(uint32_t pid){
    struct nova_process_image *image=nova_process_find_any(&nova_processes,pid);
    if(!image)return false;
    struct nova_user_space *space=&nova_user_spaces[nova_process_index(image)];
    if(image->owner_retirement_pending){
        if(!nova_user_space_is_empty(space))return false;
        return nova_process_drop_owned_guarded(&nova_processes,pid,
            nova_process_page_phys,&nova_image_guard_ops,
            nova_retire_owner_callback,NULL);
    }
    if(!space->teardown_started &&
       !nova_offline_drop_preflight(image,&nova_processes,space,
            &nova_user_pt_ops,nova_process_page_phys,
            &nova_image_guard_ops,NULL))return false;
    (void)nova_save_unregister(&nova_private_saves,pid);
    (void)nova_cap_unregister(&nova_app_policy,pid);
    if(!nova_user_space_is_empty(space) &&
       !nova_user_space_destroy(space,&nova_user_pt_ops))return false;
    return nova_process_drop_owned_guarded(&nova_processes,pid,
        nova_process_page_phys,&nova_image_guard_ops,
        nova_retire_owner_callback,NULL);
}

static void shell_execute(void){
    if(nova_file_equal(shell_input,"HELP"))
        shell_result("PSTAGE PBROKER PBUF PACCESS PDROP ELFCHK HELP");
    else if(nova_file_equal(shell_input,"LS")){
        char list[100]="";
        for(size_t i=0;i<NOVA_FILE_COUNT;i++){
            if(!nova_files[i].used)continue;
            if(list[0])nova_append_text(list,sizeof(list)," ");
            nova_append_text(list,sizeof(list),nova_files[i].name);
        }
        shell_result(list);
    }
    else if(nova_file_equal(shell_input,"UNAME"))shell_result("NOVA-OS NATIVE DEVELOPMENT X86_64");
    else if(nova_file_equal(shell_input,"TICKS"))
        nova_show_metric("TIMER IRQ HANDLER CALLS ",nova_timer_ticks,NULL,0);
    else if(nova_file_equal(shell_input,"MEM"))
        nova_show_metric("USABLE RAM (MiB) ",usable_memory_mb,NULL,0);
    else if(nova_file_equal(shell_input,"PMM"))
        nova_show_metric("PMM FREE=",nova_free_pages()," / TOTAL=",nova_pmm.pages);
    else if(nova_file_equal(shell_input,"TASKS"))
        nova_show_metric("JOBS=",nova_job_count," RUNS=",nova_job_total_runs());
    else if(nova_file_equal(shell_input,"PCI"))
        nova_show_metric("PCI DEVICES=",nova_pci.devices," NET=",nova_pci.network);
    else if(nova_file_equal(shell_input,"DATE")){
        char date[20];
        shell_result(nova_clock_string(date)?date:"RTC CLOCK UNAVAILABLE");
    }
    else if(nova_file_equal(shell_input,"CPU")){
        char v[100]="CPU: ";
        nova_append_text(v,sizeof(v),nova_cpu.vendor);
        nova_append_text(v,sizeof(v),nova_cpu.hypervisor?" (VM)":" (NATIVE)");
        nova_append_text(v,sizeof(v),nova_cpu.vmx?" VMX:ADVERTISED":" VMX:NO");
        nova_append_text(v,sizeof(v),nova_cpu.svm?" SVM:ADVERTISED":" SVM:NO");
        shell_result(v);
    }
    else if(nova_file_equal(shell_input,"STAT"))
        nova_show_metric("RAM FILES ",nova_file_count()," / SLOTS ",NOVA_FILE_COUNT);
    else if(nova_file_equal(shell_input,"DISK")){
        if(nova_ata.present)nova_show_metric("IDE READ-ONLY SECTORS: ",nova_ata.sectors,NULL,0);
        else shell_result("NO LEGACY IDE DISK DETECTED");
    }
    else if(nova_file_equal(shell_input,"SECTOR0")){
        uint8_t bytes[512];
        if(!nova_ata_read_sector(0,bytes))shell_result("READ-ONLY DISK SECTOR UNAVAILABLE");
        else shell_result((bytes[510]==0x55 && bytes[511]==0xAA)?
                          "SECTOR0 HAS MBR SIGNATURE":"SECTOR0 READ OK (NO MBR SIGNATURE)");
    }
    else if(nova_file_equal(shell_input,"FATSTAT")){
        if(nova_disk_fat16.mounted)
            nova_show_metric("FAT16 CLUSTERS=",nova_disk_fat16.cluster_count,
                             " SPCL=",nova_disk_fat16.sectors_per_cluster);
        else shell_result("NO READABLE FAT16 VOLUME");
    }
    else if(nova_file_equal(shell_input,"FATLS")){
        if(!nova_disk_fat16.mounted)shell_result("NO READABLE FAT16 VOLUME");
        else{
            char names[100]="";
            for(size_t i=0;i<6;i++){
                struct nova_fat_file file;
                if(!nova_fat16_entry(&nova_disk_fat16,i,&file))break;
                if(names[0])nova_append_text(names,sizeof(names)," ");
                nova_append_text(names,sizeof(names),file.name);
            }
            shell_result(names[0]?names:"FAT16 ROOT DIRECTORY EMPTY");
        }
    }
    else if(shell_input[0]=='F'&&shell_input[1]=='A'&&
            shell_input[2]=='T'&&shell_input[3]=='C'&&
            shell_input[4]=='A'&&shell_input[5]=='T'&&
            shell_input[6]==' '){
        if(!nova_disk_fat16.mounted)shell_result("NO READABLE FAT16 VOLUME");
        else{
            struct nova_fat_file file;
            if(!nova_fat16_find(&nova_disk_fat16,shell_input+7,&file))
                shell_result("FAT16 FILE NOT FOUND");
            else if(file.size>90)shell_result("FILE TOO LARGE FOR TERMINAL (MAX 90 BYTES)");
            else {
                uint8_t bytes[91];
                if(!nova_fat16_read(&nova_disk_fat16,&file,0,bytes,file.size))
                    shell_result("FAT16 READ ERROR");
                else{
                    for(uint32_t i=0;i<file.size;i++)
                        if(bytes[i]<32||bytes[i]>126)bytes[i]='.';
                    bytes[file.size]=0;
                    shell_result((const char*)bytes);
                }
            }
        }
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='L'&&
            shell_input[2]=='S'&&shell_input[3]==' '){
        char list[100]="";
        for(size_t i=0;i<6;i++){
            struct nova_vfs_entry entry;
            if(!nova_vfs_list(&nova_vfs_state,shell_input+4,i,&entry))break;
            if(list[0])nova_append_text(list,sizeof(list)," ");
            nova_append_text(list,sizeof(list),entry.name);
        }
        shell_result(list[0]?list:"NO FILES OR VOLUME UNAVAILABLE");
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='C'&&
            shell_input[2]=='A'&&shell_input[3]=='T'&&shell_input[4]==' '){
        uint32_t file_size=0;bool ro=false;
        if(!nova_vfs_size(&nova_vfs_state,shell_input+5,&file_size,&ro))
            shell_result("FILE NOT FOUND");
        else if(file_size>90)shell_result("FILE TOO LARGE (MAX 90 BYTES)");
        else{
            uint8_t bytes[91];
            if(!nova_vfs_read(&nova_vfs_state,shell_input+5,0,bytes,file_size))
                shell_result("FILE READ ERROR");
            else{
                for(uint32_t i=0;i<file_size;i++)
                    if(bytes[i]<32||bytes[i]>126)bytes[i]='.';
                bytes[file_size]=0;
                shell_result((const char*)bytes);
            }
        }
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='S'&&
            shell_input[2]=='T'&&shell_input[3]=='A'&&
            shell_input[4]=='T'&&shell_input[5]==' '){
        uint32_t size=0;bool ro=false;
        if(!nova_vfs_size(&nova_vfs_state,shell_input+6,&size,&ro))
            shell_result("FILE NOT FOUND");
        else nova_show_metric(ro?"READ-ONLY SIZE: ":"RAM FILE SIZE: ",size,NULL,0);
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='T'&&
            shell_input[2]=='O'&&shell_input[3]=='U'&&
            shell_input[4]=='C'&&shell_input[5]=='H'&&shell_input[6]==' '){
        shell_result(nova_vfs_create(&nova_vfs_state,shell_input+7)?
            "RAM FILE CREATED":"CREATE DENIED OR FILE EXISTS");
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='R'&&
            shell_input[2]=='M'&&shell_input[3]==' '){
        bool ok=nova_vfs_remove(&nova_vfs_state,shell_input+4);
        if(ok){file_open=-1;finder_page=0;}
        shell_result(ok?"RAM FILE DELETED":"REMOVE DENIED OR NOT FOUND");
    }
    else if(shell_input[0]=='V'&&shell_input[1]=='W'&&
            shell_input[2]=='R'&&shell_input[3]=='I'&&
            shell_input[4]=='T'&&shell_input[5]=='E'&&shell_input[6]==' '){
        char *path=shell_input+7;
        char *content=path;
        while(*content&&*content!=' ')content++;
        if(!*content)shell_result("USAGE: VWRITE RAM:/FILE.TXT TEXT");
        else{
            *content++=0;
            size_t length=0;while(content[length])length++;
            shell_result(nova_vfs_write(&nova_vfs_state,path,(const uint8_t*)content,length)?
                "RAM FILE UPDATED":"WRITE DENIED (DISK IS READ-ONLY)");
        }
    }
    else if(shell_input[0]=='E'&&shell_input[1]=='L'&&
            shell_input[2]=='F'&&shell_input[3]=='C'&&
            shell_input[4]=='H'&&shell_input[5]=='K'&&shell_input[6]==' '){
        struct nova_elf_info info;
        enum nova_elf_result result=nova_elf_check_path(shell_input+7,&info);
        shell_result(nova_elf_result_name(result));
    }
    else if(shell_input[0]=='E'&&shell_input[1]=='L'&&
            shell_input[2]=='F'&&shell_input[3]=='P'&&
            shell_input[4]=='A'&&shell_input[5]=='G'&&
            shell_input[6]=='E'&&shell_input[7]=='S'&&shell_input[8]==' '){
        struct nova_elf_info info;
        enum nova_elf_result result=nova_elf_check_path(shell_input+9,&info);
        if(result==NOVA_ELF_OK)
            nova_show_metric("APP PAGES=",info.pages," SEGMENTS=",info.load_count);
        else shell_result(nova_elf_result_name(result));
    }
    else if(nova_file_equal(shell_input,"PLIST"))
        nova_show_metric("STAGED IMAGES=",nova_process_count(&nova_processes),
                          " / SLOTS=",NOVA_PROCESS_SLOTS);
    else if(shell_input[0]=='P'&&shell_input[1]=='S'&&
            shell_input[2]=='T'&&shell_input[3]=='A'&&
            shell_input[4]=='G'&&shell_input[5]=='E'&&shell_input[6]==' '){
        const char *path=shell_input+7;
        uint32_t file_size=0;bool read_only=false;
        if(!nova_retry_pending_stage_rollbacks())
            shell_result("PSTAGE ROLLBACK PENDING; RETRY PSTAGE");
        else if(!nova_vfs_size(&nova_vfs_state,path,&file_size,&read_only))
            shell_result("PROGRAM FILE NOT FOUND");
        else{
            struct nova_elf_path source={.vfs=&nova_vfs_state,.path=path};
            uint32_t pid=0;
            uint64_t owner=0;
            if(!nova_owner_create(&owner))
                shell_result("PROCESS OWNER REGISTRY FULL");
            else{
            enum nova_process_result status=nova_process_stage_owned_guarded(
                &nova_processes,path,nova_elf_from_vfs,&source,file_size,
                nova_process_page_phys,&nova_image_guard_ops,owner,NULL,&pid);
            if(status==NOVA_PROCESS_OK){
                struct nova_process_image *img=nova_process_find(&nova_processes,pid);
                size_t slot=nova_process_index(img);
                enum nova_pt_result mapped=nova_user_space_prepare(
                    &nova_user_spaces[slot],&nova_user_pt_ops,img);
                if(mapped==NOVA_PT_OK){
                    /* All new staged images are registered with ZERO rights.
                     * No app-visible grant command exists in this kernel. */
                    if(nova_cap_register(&nova_app_policy,&nova_processes,pid)){
                        if(nova_save_register(&nova_private_saves,&nova_processes,pid))
                            nova_show_metric("IMAGE STAGED, NO RIGHTS PID=",pid,NULL,0);
                        else{
                            /* Never leave a half-registered image behind. */
                            if(!nova_drop_staged_process(pid))
                                shell_result("ROLLBACK INCOMPLETE; RETRY PDROP");
                            else shell_result("PRIVATE SAVE SLOT UNAVAILABLE");
                        }
                    }else{
                        if(!nova_drop_staged_process(pid))
                            shell_result("ROLLBACK INCOMPLETE; RETRY PDROP");
                        else shell_result("CAPABILITY REGISTRY FULL");
                    }
                }else{
                    /* Both stack and table frames roll back on any failure. */
                    if(!nova_drop_staged_process(pid))
                        shell_result("ROLLBACK INCOMPLETE; RETRY PDROP");
                    else shell_result(nova_pt_status_name(mapped));
                }
            }else{
                if(status!=NOVA_PROCESS_ROLLBACK_PENDING)
                    (void)nova_owner_retire(owner);
                shell_result(nova_process_result_name(status));
            }
            }
        }
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='I'&&
            shell_input[2]=='N'&&shell_input[3]=='F'&&
            shell_input[4]=='O'&&shell_input[5]==' '){
        struct nova_process_image *p=nova_process_find(
            &nova_processes,nova_pid_parse(shell_input+6));
        if(p)nova_show_metric("PAGES=",p->page_count,
                              " SEGMENTS=",p->segments);
        else shell_result("STAGED IMAGE NOT FOUND");
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='T'&&
            shell_input[2]=='I'&&shell_input[3]=='N'&&
            shell_input[4]=='F'&&shell_input[5]=='O'&&shell_input[6]==' '){
        struct nova_process_image *p=nova_process_find(
            &nova_processes,nova_pid_parse(shell_input+7));
        if(!p)shell_result("STAGED IMAGE NOT FOUND");
        else{
            struct nova_page_table *tree=&nova_user_spaces[nova_process_index(p)].page_tables;
            if(tree->prepared)
                nova_show_metric("OFFLINE PTABLES=",tree->tables_used,
                    " MAPPED PAGES=",tree->mapped_pages);
            else shell_result("NO OFFLINE PAGING TREE");
        }
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='S'&&
            shell_input[2]=='T'&&shell_input[3]=='A'&&
            shell_input[4]=='C'&&shell_input[5]=='K'&&shell_input[6]==' '){
        struct nova_process_image *p=nova_process_find(
            &nova_processes,nova_pid_parse(shell_input+7));
        if(!p)shell_result("STAGED IMAGE NOT FOUND");
        else{
            struct nova_user_space *u=&nova_user_spaces[nova_process_index(p)];
            if(nova_user_stack_guard_is_unmapped(u))
                nova_show_metric("RW STACK PAGES=",u->stack_count," GUARD=",1);
            else shell_result("USER STACK PREPARATION INVALID");
        }
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='A'&&
            shell_input[2]=='C'&&shell_input[3]=='C'&&
            shell_input[4]=='E'&&shell_input[5]=='S'&&
            shell_input[6]=='S'&&shell_input[7]==' '){
        uint32_t pid=nova_pid_parse(shell_input+8);
        if(!nova_process_find(&nova_processes,pid))
            shell_result("STAGED IMAGE NOT FOUND");
        else nova_show_metric("GRANTED RIGHTS (BITMASK)=",
             nova_cap_current(&nova_app_policy,&nova_processes,pid),NULL,0);
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='B'&&
            shell_input[2]=='R'&&shell_input[3]=='O'&&
            shell_input[4]=='K'&&shell_input[5]=='E'&&
            shell_input[6]=='R'&&shell_input[7]==' '){
        uint32_t pid=nova_pid_parse(shell_input+8);
        struct nova_broker_request request={0};
        struct nova_broker_response response;
        request.operation=NOVA_BROKER_VERSION;
        if(nova_broker_dispatch(&nova_kernel_broker,pid,&request,
                                &response)==NOVA_BROKER_OK)
            nova_show_metric("OFFLINE BROKER ABI=",response.version,NULL,0);
        else shell_result("NO STAGED APP BROKER IDENTITY");
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='B'&&
            shell_input[2]=='U'&&shell_input[3]=='F'&&shell_input[4]==' '){
        uint32_t pid=nova_pid_parse(shell_input+5);
        struct nova_process_image *p=nova_process_find(&nova_processes,pid);
        if(!p)shell_result("STAGED IMAGE NOT FOUND");
        else{
            struct nova_user_space *space=&nova_user_spaces[nova_process_index(p)];
            bool writable=nova_user_span_accessible(space,
                                   space->initial_rsp,16u,true);
            bool guard=nova_user_span_accessible(space,
                                   space->guard_base,16u,true);
            shell_result(writable&&!guard?
                "OFFLINE STACK VALID; GUARD BLOCKED":"OFFLINE BUFFER MAP INVALID");
        }
    }
    else if(shell_input[0]=='P'&&shell_input[1]=='D'&&
            shell_input[2]=='R'&&shell_input[3]=='O'&&            shell_input[4]=='P'&&shell_input[5]==' '){
        uint32_t pid=nova_pid_parse(shell_input+6);
        struct nova_process_image *p=nova_process_find(&nova_processes,pid);
        if(!p)shell_result("STAGED IMAGE NOT FOUND");
        else{
            bool ok=nova_drop_staged_process(pid);
            struct nova_process_image *remaining=nova_process_find_any(&nova_processes,pid);
            if(ok)
                shell_result("IMAGE+STACK+TABLES+OWNER RELEASED");
            else if(remaining&&remaining->owner_retirement_pending)
                shell_result("OWNER RETIRE FAILED; RESOLVE ORPHAN FRAMES THEN RETRY PDROP");
            else
                shell_result("PDROP BLOCKED; CHECK OWNERSHIP OR RETRY");
        }
    }
    else if(nova_file_equal(shell_input,"CLEAR")){
        for(int i=0;i<3;i++)shell_output[i][0]=0;
    }else if(shell_input[0]=='C'&&shell_input[1]=='A'&&
             shell_input[2]=='T'&&shell_input[3]==' '){
        struct nova_file *f=nova_file_find(shell_input+4);
        shell_result(f?f->data:"FILE NOT FOUND");
    }else if(shell_input[0]=='T'&&shell_input[1]=='O'&&
             shell_input[2]=='U'&&shell_input[3]=='C'&&
             shell_input[4]=='H'&&shell_input[5]==' '){
        shell_result(nova_file_create(shell_input+6)?"FILE CREATED":"INVALID, FULL OR EXISTS");
    }else if(shell_input[0]=='R'&&shell_input[1]=='M'&&
             shell_input[2]==' '){
        bool deleted=nova_file_delete(shell_input+3);
        if(deleted){file_open=-1;finder_page=0;}
        shell_result(deleted?"FILE DELETED":"NOT FOUND OR PROTECTED");
    }else if(shell_input[0]=='W'&&shell_input[1]=='R'&&
             shell_input[2]=='I'&&shell_input[3]=='T'&&
             shell_input[4]=='E'&&shell_input[5]==' '){
        char *name=shell_input+6;
        char *body=name;
        while(*body&&*body!=' ')body++;
        if(!*body)shell_result("USE WRITE FILENAME TEXT");
        else{
            *body++=0;
            size_t len=0;while(body[len])len++;
            bool written=nova_file_write(name,body,len);
            shell_result(written?"FILE UPDATED IN RAM":"FILE NOT FOUND / TOO LONG");
        }
    }else shell_result("UNKNOWN COMMAND - TYPE HELP");
    shell_len=0;shell_input[0]=0;
}
static void open_app(int app){
    if(app<0||app>6)return;
    window_visible=1;
    screen=app;
    serial_log("NOVA_APP_OPEN\n");
}
static void mouse_click(int x,int y){
    // Floating dock.
    if(y>=694&&y<=780){
        for(int i=0;i<7;i++)if(x>=349+i*82 && x<=415+i*82){
            open_app(i);return;
        }
    }
    // Desktop shortcut icons on the right.
    if(x>=1153&&x<=1240){
        if(y>=92&&y<187){open_app(1);return;}
        if(y>=214&&y<309){open_app(2);return;}
        if(y>=336&&y<431){open_app(3);return;}
    }
    // Menu button restores the Welcome app.
    if(y<38 && x<150){open_app(0);return;}
    if(!window_visible)return;
    if(y>=87&&y<117){
        if(x>=170&&x<192){window_visible=0;return;}
        if(x>=194&&x<218){window_visible=0;return;}
        if(x>=221&&x<243){open_app(1);return;} // Green: switch to Finder
    }
    for(int i=0;i<6;i++){
        int yy=181+i*57;
        if(x>=164&&x<=356 && y>=yy-7&&y<=yy+33){open_app(i);return;}
    }
    if(x>=169&&x<=355&&y>=596&&y<=628){open_app(6);return;}
    if(screen==4&&y>=336&&y<=510){
        if(x>=423&&x<=722)night=0;
        if(x>=742&&x<=1041)night=1;
    }
    if(screen==1){
        if(file_open>=0){
            if(x>=406&&x<494&&y>=265&&y<296)file_open=-1;
            return;
        }
        if(y>=518&&y<=560){
            if(x>=875&&x<966){if(finder_page>0)finder_page--;return;}
            if(x>=966&&x<=1060){
                if((size_t)((finder_page+1)*8)<nova_file_count())finder_page++;
                return;
            }
        }
        for(int i=0;i<8;i++){
            int tx=400+(i%4)*165,ty=266+(i/4)*119;
            if(x>=tx&&x<tx+153&&y>=ty&&y<ty+114){
                file_open=nova_file_slot_by_ordinal((size_t)(finder_page*8+i));
                return;
            }
        }
    }
    if(screen==0){
        if(y>=421&&y<=560&&x>=395&&x<=717){open_app(1);return;}
        if(y>=421&&y<=560&&x>=736&&x<=1065){open_app(3);return;}
    }
}
static void keyboard_scancode(uint8_t key){
    enum nova_game_action game_event=nova_game_scan(&nova_game_keys,key);
    if(key==0xE0 || key==0xE1)return;
    if(key&0x80)return;
    int changed=0;
    if(key==0x01){open_app(0);changed=1;}
    if(screen!=2 && screen!=6 && key>=0x02 && key<=0x08){
        open_app((int)key-0x02);changed=1;
    }
    if(key==0x14 && screen!=2&&screen!=6){night=!night;changed=1;}
    if(screen==2 && key!=0x01) {
        if(key==0x0E && note_length>0){note[--note_length]=0;changed=1;}
        else {
            char c=letter(key);
            if(c && note_length<62){note[note_length++]=c;note[note_length]=0;changed=1;}
        }
        if(changed)nova_file_write("NOTES.TXT",note,note_length);
    }
    if(screen==6 && key!=0x01) {
        if(key==0x0E && shell_len>0){shell_input[--shell_len]=0;changed=1;}
        else if(key==0x1C){shell_execute();changed=1;}
        else{
            char c=letter(key);
            if(c&&shell_len<49){shell_input[shell_len++]=c;shell_input[shell_len]=0;changed=1;}
        }
    }
    if(screen==3){
        if(game_event==NOVA_GAME_PAUSE){
            arcade_paused=!arcade_paused;
            changed=1;
        }else if(!arcade_paused){
            int prev=player;
            if(game_event==NOVA_GAME_LEFT)move(-1,0);
            if(game_event==NOVA_GAME_RIGHT)move(1,0);
            if(game_event==NOVA_GAME_UP)move(0,-1);
            if(game_event==NOVA_GAME_DOWN)move(0,1);
            if(prev!=player)changed=1;
        }
    }
    if(changed)redraw();
}
/* Executed through the x86-64 interrupt stub with interrupts disabled.
 * Keep short, nonblocking and side-effect free except for the PIC EOI.
 */
void nova_timer_interrupt(void){
    nova_timer_ticks++;
    if(nova_timer_ticks==1)serial_log("NOVA_IRQ_HANDLER_CALLED\n");
    if(nova_timer_ticks==100)serial_log("NOVA_TIMER_1S_OK\n");
    __asm__ volatile("outb %0,%1"::"a"((uint8_t)0x20),"Nd"((uint16_t)0x20));
}
/* Fatal exceptions are never resumed. Assembly captures vector, CPU
 * error code, RIP and registers without touching absent ring-0 RSP/SS.
 * Keep this path serial-only: framebuffer and heap may themselves be broken.
 * No IST/double-fault stack yet; this is diagnostic groundwork, not recovery.
 */
__attribute__((noreturn))
void nova_exception_panic(const struct nova_fault_frame *frame){
    __asm__ volatile("cli" ::: "memory");
    uint64_t cr2=0;
    if(frame && frame->vector==14)
        __asm__ volatile("mov %%cr2,%0":"=r"(cr2));
    char report[320];
    if(nova_fault_format(frame,cr2,report,sizeof(report))){
        serial_log(report);
        serial_log("\n");
    }else serial_log("NOVA_EXCEPTION_FATAL FORMAT_FAILURE\n");
    for(;;)__asm__ volatile("cli; hlt");
}

static void input_loop(void){
    bool was_pressed=false;
    uint64_t last_tick=nova_timer_ticks;
    uint32_t polling_fallback=0;
    for(;;){
        uint64_t now=nova_timer_ticks;
        if(now!=last_tick){
            last_tick=now;
            polling_fallback=0;
            // Run kernel jobs from PIT ticks when available.
            if(now%5==0)nova_job_step();
        }else if((++polling_fallback & 0x7FFFFu)==0){
            // Fallback for VMs without a functioning legacy IRQ0.
            nova_job_step();
        }
        uint8_t status=inb(0x64);
        if(!(status&1)){__asm__ volatile("pause");continue;}
        uint8_t value=inb(0x60);
        if(status&0x20){
            if(nova_mouse_byte(value)){
                cursor_hide();
                if(mouse.left&&!was_pressed){
                    mouse_click(mouse.x,mouse.y);
                    redraw();
                    serial_log("NOVA_MOUSE_CLICK\n");
                }
                was_pressed=mouse.left;
                if(!cursor_drawn)cursor_paint();
            }
        }else keyboard_scancode(value);
    }
}

void kmain(void){
    if(!LIMINE_BASE_REVISION_SUPPORTED(base_revision))idle();
    if(!fb_request.response||fb_request.response->framebuffer_count<1)idle();
    fb=fb_request.response->framebuffers[0];
    if(!fb||fb->bpp!=32||fb->memory_model!=LIMINE_FRAMEBUFFER_RGB||fb->width<800||fb->height<600)idle();
    serial_init();
    if(nova_memmap_request.response){
        for(uint64_t i=0;i<nova_memmap_request.response->entry_count;i++){
            struct limine_memmap_entry *entry=nova_memmap_request.response->entries[i];
            if(entry->type==LIMINE_MEMMAP_USABLE)
                usable_memory_mb+=entry->length/1048576u;
        }
    }
    serial_log("NOVA_KERNEL_BOOT_OK\n");
    if(!nova_pmm_init(nova_memmap_request.response,nova_hhdm_request.response)){
        serial_log("NOVA_PMM_UNAVAILABLE\n");
    }else{
        serial_log("NOVA_PMM_READY\n");
        nova_pmm_test_ok=nova_pmm_self_test();
        serial_log(nova_pmm_test_ok?"NOVA_PMM_SELFTEST_OK\n":"NOVA_PMM_SELFTEST_FAILED\n");
    }
    if(nova_cpu_detect())serial_log("NOVA_CPU_READY\n");
    else serial_log("NOVA_CPU_UNAVAILABLE\n");
    /* Validate future ring-transition tables without replacing Limine's
       active GDT or loading TR. No user-mode entry is enabled here. */
    if(nova_tss_init(&nova_kernel_tss) &&
       nova_gdt_build(&nova_kernel_gdt,&nova_kernel_tss) &&
       nova_gdt_valid(&nova_kernel_gdt,&nova_kernel_tss)){
        nova_gdtr_build(&nova_kernel_gdtr,&nova_kernel_gdt);
        if(nova_kernel_gdtr.limit==sizeof(nova_kernel_gdt)-1u &&
           nova_kernel_gdtr.base==(uint64_t)(uintptr_t)&nova_kernel_gdt)
            serial_log("NOVA_GDT_TSS_CANDIDATE_READY_NOT_LOADED\n");
        else serial_log("NOVA_GDT_TSS_CANDIDATE_INVALID\n");
    }else serial_log("NOVA_GDT_TSS_CANDIDATE_INVALID\n");
    char boot_clock[20];
    if(nova_clock_string(boot_clock))serial_log("NOVA_RTC_READY\n");
    else serial_log("NOVA_RTC_UNAVAILABLE\n");
    nova_pci_scan();
    serial_log("NOVA_PCI_INVENTORY_READY\n");
    if(nova_ata_probe()){
        serial_log("NOVA_ATA_PRIMARY_DETECTED\n");
        serial_log(nova_ata_readonly_selftest()?"NOVA_ATA_READ0_OK\n":"NOVA_ATA_READ0_FAILED\n");
        if(nova_fat16_mount(&nova_disk_fat16,nova_disk_sector_read,NULL,nova_ata.sectors))
            serial_log("NOVA_FAT16_READONLY_MOUNTED\n");
        else serial_log("NOVA_FAT16_NOT_FOUND\n");
    }else serial_log("NOVA_ATA_NO_DISK\n");
    bool jobs_ready=nova_job_add("HEARTBEAT",nova_job_heartbeat);
    jobs_ready=jobs_ready && nova_job_add("MEMORY",nova_job_memory_poll);
    jobs_ready=jobs_ready && nova_job_add("RAMFS",nova_job_file_health);
    if(jobs_ready){
        nova_job_step();nova_job_step();nova_job_step();
        bool scheduler_controls_ok=nova_job_total_runs()==3 &&
            !nova_job_add("MEMORY",nova_job_memory_poll) &&
            nova_job_set_enabled("MEMORY",false);
        nova_job_step();nova_job_step();
        scheduler_controls_ok=scheduler_controls_ok && nova_jobs[1].runs==1 &&
            nova_job_set_enabled("MEMORY",true);
        nova_job_step();nova_job_step();nova_job_step();
        scheduler_controls_ok=scheduler_controls_ok && nova_jobs[1].runs==2 &&
            nova_job_total_runs()==8;
        serial_log(scheduler_controls_ok?"NOVA_SCHED_SELFTEST_OK\n":"NOVA_SCHED_SELFTEST_FAILED\n");
    }
    if(nova_mouse_init())serial_log("NOVA_PS2_MOUSE_ENABLED\n");
    else serial_log("NOVA_PS2_MOUSE_UNAVAILABLE\n");
    struct nova_file *initial=nova_file_find("NOTES.TXT");
    if(initial)serial_log("NOVA_RAMFS_READY\n");
    serial_log(nova_ramfs_self_test()?"NOVA_RAMFS_SELFTEST_OK\n":"NOVA_RAMFS_SELFTEST_FAILED\n");
    serial_log("NOVA_VFS_READY\n");
    serial_log("NOVA_PROCESS_IMAGE_TABLE_READY\n");
    serial_log("NOVA_OFFLINE_PAGING_PREPARER_READY\n");
    serial_log("NOVA_OFFLINE_GUARDED_STACK_READY\n");
    serial_log("NOVA_APP_CAPABILITIES_DEFAULT_DENY\n");
    serial_log("NOVA_OFFLINE_BROKER_ABI_V1_READY\n");
    serial_log("NOVA_PRIVATE_RAM_SAVES_READY\n");
    if(nova_interrupts_init()){
        serial_log("NOVA_IDT_PIT_READY\n");
        // Exercise the IDT + IRQ0 stub synchronously before real IRQs are enabled.
        uint64_t before_sw_irq=nova_timer_ticks;
        __asm__ volatile("int $0x20");
        if(nova_timer_ticks==before_sw_irq+1){
            serial_log("NOVA_IRQ_SW_TEST_OK\n");
            nova_interrupts_enable();
        }else{
            /* Do not enable hardware IRQ delivery if the IDT entry/stub
               failed its synchronous self-test. Leave IF cleared. */
            serial_log("NOVA_IRQ_SW_TEST_FAILED\n");
        }
        uint64_t flags;
        __asm__ volatile("pushfq; popq %0":"=r"(flags)::"memory");
        serial_log((flags&0x200)?"NOVA_IF_ENABLED\n":"NOVA_IF_DISABLED\n");
        serial_log(inb(0x21)==0xFE?"NOVA_PIC_MASK_OK\n":"NOVA_PIC_MASK_UNEXPECTED\n");
    }
    redraw();input_loop();idle();
}