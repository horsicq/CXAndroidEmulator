/* SPDX-License-Identifier: MIT */
/* End-to-end tests for Unicode layout, locale direction and input callbacks. */
#include "guest_machine.h"
#include <stdint.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "shaping:%d: %s\n", __LINE__, #x); return 1; } } while (0)
typedef struct { unsigned x, y, w, h; } rect;
static int geometry(guest_machine *g, uint32_t id, rect *r) {
    return guest_android_view_geometry(g, id, &r->x, &r->y, &r->w, &r->h);
}
static int click(guest_machine *g, unsigned x, unsigned y) {
    xxemul_input_event e = {0};
    e.type = XXEMUL_INPUT_POINTER_ABSOLUTE; e.x = (int)x; e.y = (int)y;
    CHECK(guest_device_input(g, &e) == XXEMUL_STATUS_OK);
    e.type = XXEMUL_INPUT_POINTER_BUTTON; e.button = 1; e.pressed = 1;
    CHECK(guest_device_input(g, &e) == XXEMUL_STATUS_OK);
    e.pressed = 0; CHECK(guest_device_input(g, &e) == XXEMUL_STATUS_OK);
    return 0;
}
static uint64_t image_hash(const xxemul_video_frame *f, rect r) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned y = 0; y < r.h && r.y + y < f->height; ++y) {
        const uint32_t *p = (const uint32_t *)((const unsigned char *)f->pixels + (r.y + y)*f->stride);
        for (unsigned x = 0; x < r.w && r.x + x < f->width; ++x) h = (h ^ p[r.x+x]) * 1099511628211ull;
    }
    return h;
}
/* Text panels are white; inspect visible ink rather than an implementation's
 * internal glyph representation. */
static int ink_bounds(const xxemul_video_frame *f, rect r, unsigned *left, unsigned *right, unsigned *top, unsigned *bottom) {
    unsigned x0 = r.w, x1 = 0, y0 = r.h, y1 = 0; int found = 0;
    for (unsigned y = 0; y < r.h && r.y + y < f->height; ++y) {
        const uint32_t *p = (const uint32_t *)((const unsigned char *)f->pixels + (r.y + y)*f->stride);
        for (unsigned x = 0; x < r.w && r.x + x < f->width; ++x) {
            if ((p[r.x+x] & 0x00ffffffu) != 0x00ffffffu) {
                if (x < x0) x0 = x; if (x > x1) x1 = x;
                if (y < y0) y0 = y; if (y > y1) y1 = y; found = 1;
            }
        }
    }
    *left=x0; *right=x1; *top=y0; *bottom=y1; return found;
}
static int run(const char *path, const char *locale, int rtl) {
    guest_options o={0}; char error[512]={0}; uint64_t steps, before;
    guest_result state=GUEST_RUNNING; xxemul_video_frame f;
    rect arabic, hebrew, mixed, first, second, sw, status, replacement;
    unsigned al,ar,at,ab, hl,hr,ht,hb, ml,mr,mt,mb;
    o.path=path; o.enable_display=1; o.resource_density=1.0f; o.resource_locale=locale;
    guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
    for(int i=0;i<8 && state==GUEST_RUNNING;++i) state=guest_run(g,100000,&steps);
    if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
    xxemul_devices *d=xxemul_devices_create(); CHECK(d);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    CHECK(f.format==XXEMUL_VIDEO_ARGB32);
    CHECK(geometry(g,0x7f060000u,&arabic) && geometry(g,0x7f060001u,&hebrew));
    CHECK(geometry(g,0x7f060002u,&mixed) && geometry(g,0x7f060004u,&first) && geometry(g,0x7f060005u,&second));
    CHECK(geometry(g,0x7f060006u,&sw) && geometry(g,0x7f060008u,&status) && geometry(g,0x7f060009u,&replacement));
    CHECK(first.w && second.w && sw.w && status.w && arabic.w && replacement.w);
    CHECK(rtl ? first.x>second.x : first.x<second.x);
    CHECK(ink_bounds(&f,arabic,&al,&ar,&at,&ab));
    CHECK(ink_bounds(&f,hebrew,&hl,&hr,&ht,&hb));
    CHECK(ink_bounds(&f,mixed,&ml,&mr,&mt,&mb));
    /* START and END resolve against locale rather than script direction. */
    if(rtl) { CHECK(al>arabic.w/2); CHECK(hr<hebrew.w/2); }
    else { CHECK(ar<arabic.w/2); CHECK(hl>hebrew.w/2); }
    /* A renderer that substitutes every UTF-8 byte with '?' produces exactly
     * the repeated replacement sample. Compare whole equivalent panels. */
    CHECK(arabic.w==replacement.w && arabic.h==replacement.h);
    CHECK(image_hash(&f,arabic)!=image_hash(&f,replacement));
    before=image_hash(&f,status); CHECK(click(g,sw.x+sw.w/2,sw.y+sw.h/2)==0);
    CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
    CHECK(image_hash(&f,status)!=before);
    xxemul_devices_destroy(d); guest_close(g); return 0;
}
int main(int argc,char **argv) { CHECK(argc==2); CHECK(run(argv[1],"en",0)==0); CHECK(run(argv[1],"ar",1)==0); return 0; }
