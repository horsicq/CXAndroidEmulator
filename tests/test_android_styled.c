#if defined(CX_ANDROID_PIXEL_RENDERER)
#include "guest_machine.h"
#include <stdint.h>
#include <stdio.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"styled:%d: %s\n",__LINE__,#x); return 1; } } while(0)
typedef struct { unsigned x,y,w,h; } rect;
static int geo(guest_machine *g,uint32_t id,rect *r) { return guest_android_view_geometry(g,id,&r->x,&r->y,&r->w,&r->h); }
static int pointer(guest_machine *g,int x,int y,int pressed) { xxemul_input_event e={0}; e.type=XXEMUL_INPUT_POINTER_ABSOLUTE; e.x=x;e.y=y; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); e.type=XXEMUL_INPUT_POINTER_BUTTON;e.button=1;e.pressed=pressed;CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);return 0; }
static uint64_t hash(const xxemul_video_frame *f,rect r) { uint64_t h=0; for(unsigned y=r.y;y<r.y+r.h && y<f->height;y++) {const uint32_t *p=(const uint32_t*)((const unsigned char*)f->pixels+y*f->stride);for(unsigned x=r.x;x<r.x+r.w && x<f->width;x++) h=h*33u+p[x];}return h; }
static unsigned color_count(const xxemul_video_frame *f,rect r,uint32_t color) {unsigned n=0;for(unsigned y=r.y;y<r.y+r.h && y<f->height;y++){const uint32_t *p=(const uint32_t*)((const unsigned char*)f->pixels+y*f->stride);for(unsigned x=r.x;x<r.x+r.w && x<f->width;x++) n+=p[x]==color;}return n;}
int main(int argc,char **argv) {
 guest_options o={0};char error[512]={0};uint64_t steps,before,after;guest_result state=GUEST_RUNNING;xxemul_video_frame f;rect title,theme,panel,sw,seek,status;
 CHECK(argc==2);o.path=argv[1];o.enable_display=1;guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error));if(!g)fprintf(stderr,"%s\n",error);CHECK(g);
 for(int i=0;i<8&&state==GUEST_RUNNING;i++)state=guest_run(g,100000,&steps);if(state==GUEST_FAILED)fprintf(stderr,"%s\n",guest_error(g));CHECK(state==GUEST_WAITING);
 xxemul_devices *d=xxemul_devices_create();CHECK(d);CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));CHECK(f.format==XXEMUL_VIDEO_ARGB32);
 CHECK(geo(g,0x7f080000u,&title)&&geo(g,0x7f080001u,&theme)&&geo(g,0x7f080002u,&panel)&&geo(g,0x7f080004u,&sw)&&geo(g,0x7f080005u,&seek)&&geo(g,0x7f080006u,&status));
 CHECK(title.w&&title.h&&theme.w&&theme.h&&sw.w&&sw.h&&seek.w&&status.h);
 CHECK(color_count(&f,title,0xff5b2630u)>0 && color_count(&f,theme,0xff5b2630u)>0);
 before=hash(&f,status); CHECK(!pointer(g,sw.x+sw.w/2,sw.y+sw.h/2,1));CHECK(!pointer(g,sw.x+sw.w/2,sw.y+sw.h/2,0));CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK&&xxemul_devices_get_frame(d,&f));after=hash(&f,status);CHECK(after!=before);
 CHECK(!pointer(g,seek.x+seek.w-10,seek.y+seek.h/2,1));CHECK(!pointer(g,seek.x+seek.w-10,seek.y+seek.h/2,0));CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK&&xxemul_devices_get_frame(d,&f));CHECK(hash(&f,status)!=after);
 CHECK(!pointer(g,panel.x+2,panel.y+2,1));CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK&&xxemul_devices_get_frame(d,&f));CHECK(color_count(&f,panel,0xffffe0d2u)>0);CHECK(!pointer(g,panel.x+2,panel.y+2,0));
 xxemul_devices_destroy(d);guest_close(g);return 0;
}
#else
/* SPDX-License-Identifier: MIT */
#include "guest_machine.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "styled test:%d: %s\n", __LINE__, #x); return 1; } } while (0)
static int click(guest_machine *g, int x, int y) {
    xxemul_input_event e = {0}; e.type=XXEMUL_INPUT_POINTER_ABSOLUTE; e.x=x; e.y=y;
    CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
    e.type=XXEMUL_INPUT_POINTER_BUTTON; e.button=1; e.pressed=1;
    CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); e.pressed=0;
    if (guest_device_input(g,&e)!=XXEMUL_STATUS_OK) { fprintf(stderr,"click: %s\n",guest_error(g)); return 1; }
    return 0;
}
static uint64_t row_hash(const xxemul_video_frame *f, int y) {
    uint64_t h=0; for(int j=y;j<y+19;j++) { const uint32_t *p=(const uint32_t *)((const unsigned char *)f->pixels+j*f->stride); for(int i=0;i<640;i++) h=h*33u+p[i]; } return h;
}
int main(int argc,char **argv) {
    guest_options o={0}; char error[512]={0}; uint64_t executed, before, changed; guest_result state=GUEST_RUNNING; xxemul_video_frame f;
    CHECK(argc==2); o.path=argv[1]; o.enable_display=1;
    guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
    for(int i=0;i<8 && state==GUEST_RUNNING;i++) state=guest_run(g,100000,&executed);
    if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
    xxemul_devices *d=xxemul_devices_create(); CHECK(d);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    CHECK(f.format==XXEMUL_VIDEO_ARGB32 && f.width==640 && f.height==480);
    { int inherited=0, themed=0;
      for(unsigned y=40;y<59;y++) {const uint32_t *p=(const uint32_t *)((const unsigned char*)f.pixels+y*f.stride); for(unsigned x=0;x<f.width;x++) if(p[x]==0xff5b2630u) inherited=1;}
      for(unsigned y=97;y<116;y++) {const uint32_t *p=(const uint32_t *)((const unsigned char*)f.pixels+y*f.stride); for(unsigned x=0;x<f.width;x++) if(p[x]==0xff5b2630u) themed=1;}
      CHECK(inherited && themed);
    }
    /* 12dp root and 10dp section padding round to the cell grid. The weighted
       zero-width label consumes the horizontal space before the Switch. */
    before=row_hash(&f,325);
    CHECK(click(g,150,165)==0); /* panel, not the switch at the far right */
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    CHECK(row_hash(&f,325)==before);
    CHECK(click(g,570,165)==0);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    changed=row_hash(&f,325); CHECK(changed!=before);
    /* Track knob centers are x=44..212. Clicking 40% must preserve the
       original value, and control-space clicks clamp to the visible ends. */
    CHECK(click(g,111,260)==0);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    CHECK(row_hash(&f,325)==changed);
    CHECK(click(g,44,260)==0);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    { uint64_t minimum=row_hash(&f,325), maximum;
      CHECK(minimum!=changed);
      CHECK(click(g,32,260)==0);
      CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(row_hash(&f,325)==minimum);
      CHECK(click(g,212,260)==0);
      CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); maximum=row_hash(&f,325);
      CHECK(maximum!=minimum && maximum!=changed);
      CHECK(click(g,500,260)==0);
      CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(row_hash(&f,325)==maximum);
      CHECK(click(g,178,260)==0); /* 80% of the actual track */
      CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
      CHECK(row_hash(&f,325)!=maximum && row_hash(&f,325)!=minimum && row_hash(&f,325)!=changed);
    }
    /* Press the padded panel itself to select the pressed drawable, then release. */
    { xxemul_input_event e={0}; int found=0;
      e.type=XXEMUL_INPUT_POINTER_ABSOLUTE; e.x=40; e.y=165; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
      e.type=XXEMUL_INPUT_POINTER_BUTTON; e.button=1; e.pressed=1; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
      CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
      for(unsigned y=135;y<192;y++) {const uint32_t *p=(const uint32_t*)((const unsigned char*)f.pixels+y*f.stride); for(unsigned x=0;x<f.width;x++) if(p[x]==0xffffe0d2u) found=1;} CHECK(found);
      e.pressed=0; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
    }
    xxemul_devices_destroy(d); guest_close(g); return 0;
}

#endif
