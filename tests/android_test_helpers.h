/* SPDX-License-Identifier: MIT */
#ifndef CX_ANDROID_TEST_HELPERS_H
#define CX_ANDROID_TEST_HELPERS_H
#include "guest_machine.h"
#include <string.h>
#include <stdint.h>
typedef struct android_test_view { uint32_t id; const char *text; int checked; unsigned x,y,w,h; } android_test_view;
static int test_view(guest_machine *g, uint32_t id, const char *text, android_test_view *out) {
    for (size_t i=0; i<guest_android_view_count(g); ++i) {
        android_test_view v;
        if (!guest_android_view_info(g,i,&v.id,&v.text,&v.checked,&v.x,&v.y,&v.w,&v.h)) return 0;
        if ((id && v.id==id) || (!id && text && !strcmp(v.text,text))) { *out=v; return 1; }
    }
    return 0;
}
static int test_click(guest_machine *g, const android_test_view *v) {
    xxemul_input_event e={0}; if(!v->w || !v->h) return 0;
    e.type=XXEMUL_INPUT_POINTER_ABSOLUTE; e.x=(int)(v->x+v->w/2); e.y=(int)(v->y+v->h/2);
    if(guest_device_input(g,&e)!=XXEMUL_STATUS_OK) return 0;
    e.type=XXEMUL_INPUT_POINTER_BUTTON; e.button=1; e.pressed=1;
    if(guest_device_input(g,&e)!=XXEMUL_STATUS_OK) return 0;
    e.pressed=0; return guest_device_input(g,&e)==XXEMUL_STATUS_OK;
}
static uint64_t test_frame_hash(const xxemul_video_frame *f) {
    uint64_t hash=1469598103934665603ull;
    const unsigned char *p=(const unsigned char *)f->pixels;
    for(size_t y=0;y<f->height;++y) for(size_t x=0;x<f->stride;++x) hash=(hash^p[y*f->stride+x])*1099511628211ull;
    return hash;
}
#endif
