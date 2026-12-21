/* SPDX-License-Identifier: MIT */
#include "guest_machine.h"
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"measured:%d: %s\n",__LINE__,#x); return 1; } } while(0)
typedef struct { unsigned x,y,w,h; } rect;
static int geometry(guest_machine *g,uint32_t id,rect *r) { return guest_android_view_geometry(g,id,&r->x,&r->y,&r->w,&r->h); }
static int click(guest_machine *g,int x,int y) { xxemul_input_event e={0}; e.type=XXEMUL_INPUT_POINTER_ABSOLUTE; e.x=x; e.y=y; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); e.type=XXEMUL_INPUT_POINTER_BUTTON; e.button=1; e.pressed=1; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); e.pressed=0; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); return 0; }
static unsigned count_color(const xxemul_video_frame *f,rect r,unsigned y0,unsigned y1,uint32_t color) { unsigned n=0; for(unsigned y=y0;y<y1 && y<f->height;y++) {const uint32_t *p=(const uint32_t*)((const unsigned char*)f->pixels+y*f->stride); for(unsigned x=r.x;x<r.x+r.w && x<f->width;x++) n+=p[x]!=color;} return n; }
static unsigned ink_runs(const xxemul_video_frame *f,rect r) { unsigned runs=0; int active=0; for(unsigned y=r.y;y<r.y+r.h && y<f->height;y++) {const uint32_t *p=(const uint32_t*)((const unsigned char*)f->pixels+y*f->stride); int ink=0; for(unsigned x=r.x;x<r.x+r.w && x<f->width;x++) if(p[x]!=0xffffffffu) {ink=1; break;} if(ink && !active) runs++; active=ink;} return runs; }
static uint64_t hash_rect(const xxemul_video_frame *f,rect r) { uint64_t h=0; for(unsigned y=r.y;y<r.y+r.h && y<f->height;y++) {const uint32_t *p=(const uint32_t*)((const unsigned char*)f->pixels+y*f->stride); for(unsigned x=r.x;x<r.x+r.w && x<f->width;x++) h=h*33u+p[x];} return h; }
static int run(const char *path,float density,int compact) {
 guest_options o={0}; char error[512]={0}; uint64_t steps, before; guest_result state=GUEST_RUNNING; xxemul_video_frame f; rect title, panel, sw, frame, child, status;
 o.path=path; o.enable_display=1; o.resource_density=density; guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
 for(int i=0;i<8 && state==GUEST_RUNNING;i++) state=guest_run(g,100000,&steps); if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
 xxemul_devices *d=xxemul_devices_create(); CHECK(d); CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(f.format==XXEMUL_VIDEO_ARGB32);
 CHECK(geometry(g,0x7f080000u,&title) && geometry(g,0x7f080001u,&panel) && geometry(g,0x7f080003u,&sw));
 CHECK(geometry(g,0x7f080004u,&frame) && geometry(g,0x7f080005u,&child) && geometry(g,0x7f080007u,&status));
 CHECK(title.x==(density>1.0f?23u:15u)); CHECK(title.w==(density>1.0f?270u:180u)); CHECK(title.h==(density>1.0f?120u:(compact?48u:80u)));
 CHECK(sw.x>panel.x+panel.w/2u); CHECK(child.x>=frame.x && child.x+child.w<=frame.x+frame.w);
 { rect outside={frame.x+frame.w,frame.y,640u-(frame.x+frame.w),frame.h};
   CHECK(count_color(&f,outside,frame.y,frame.y+frame.h,0xfffff7f2u)==0u); }
 CHECK(ink_runs(&f,title)>=2u);
 before=hash_rect(&f,status); CHECK(click(g,(int)panel.x+8,(int)sw.y+5)==0); CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(hash_rect(&f,status)==before);
 CHECK(click(g,(int)sw.x+4,(int)sw.y+5)==0); CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(hash_rect(&f,status)!=before);
 xxemul_devices_destroy(d); guest_close(g); return 0;
}
int main(int argc,char **argv) { CHECK(argc==3); CHECK(run(argv[1],1.0f,0)==0); CHECK(run(argv[1],1.5f,0)==0); CHECK(run(argv[2],1.0f,1)==0); return 0; }
