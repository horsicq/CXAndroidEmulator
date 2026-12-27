/* SPDX-License-Identifier: MIT */
/* Pixel layout for the bounded Android view tree. Included after guest.c's
 * resource and color helpers so the private view model stays internal. */
#include "android_text.h"

typedef struct android_px_rect { int x,y,w,h; } android_px_rect;
static int android_px_max(int a,int b) { return a>b?a:b; }
static int android_px_min(int a,int b) { return a<b?a:b; }
static android_px_rect android_px_intersect(android_px_rect a,android_px_rect b)
{
    int x=android_px_max(a.x,b.x), y=android_px_max(a.y,b.y);
    int r=android_px_min(a.x+a.w,b.x+b.w), d=android_px_min(a.y+a.h,b.y+b.h);
    android_px_rect out={x,y,android_px_max(0,r-x),android_px_max(0,d-y)}; return out;
}
static void android_px_fill(guest_machine *g,android_px_rect r,android_px_rect clip,uint32_t color)
{
    android_px_rect bounds={0,0,640,480}; r=android_px_intersect(android_px_intersect(r,clip),bounds);
    for(int y=r.y;y<r.y+r.h;++y) for(int x=r.x;x<r.x+r.w;++x) g->view_pixels[y*640+x]=color;
}
static int android_px_round(float v) { return v>0 ? (int)(v+0.999f) : 0; }
static int android_px_container(const struct android_view *v)
{ return android_container(v); }
static void android_px_locale(const guest_machine *g,char out[6])
{
    out[0]=g->resource_config.language[0]; out[1]=g->resource_config.language[1]; out[2]=0;
    if(out[0] && out[1] && g->resource_config.region[0] && g->resource_config.region[1]) {
        out[2]='-'; out[3]=g->resource_config.region[0]; out[4]=g->resource_config.region[1]; out[5]=0;
    }
}
static void android_px_label(const struct android_view *v,char *buffer,size_t cap)
{
    const char *s=v->text;
    switch(v->kind) {
    case ANDROID_SWITCH: case ANDROID_TOGGLE:
        s=v->checked?v->text_on:v->text_off;
        snprintf(buffer,cap,"%s%s%s",v->text,v->text[0]?" ":"",s); break;
    case ANDROID_CHECKBOX: snprintf(buffer,cap,"[%c] %s",v->checked?'x':' ',s); break;
    case ANDROID_RADIO: snprintf(buffer,cap,"(%c) %s",v->checked?'x':' ',s); break;
    default: snprintf(buffer,cap,"%s",s); break;
    }
}
static android_text_options android_px_text_options(const guest_machine *g,const struct android_view *v,const char *label,int w,int h)
{
    android_text_options o={0}; unsigned hg=android_resolve_horizontal_gravity(v->gravity,v->rtl)&7u;
    o.utf8=label; o.font_px=v->text_size ? (float)v->text_size : (float)(16.0*g->density);
    o.max_width=(float)android_px_max(w,1); o.max_height=(float)android_px_max(h,1);
    o.rtl=v->rtl; o.bold=(v->text_style&1u)!=0; o.single_line=v->single_line;
    /* The backend alignment is relative to paragraph direction. */
    if(hg==1u) o.alignment=1; else if(hg==3u) o.alignment=v->rtl?2:0;
    else if(hg==5u) o.alignment=v->rtl?0:2;
    return o;
}
static int android_px_measure(guest_machine *g,size_t index,int horizontal,int available,unsigned depth,int *failed)
{
    struct android_view *v=&g->views[index]; int n=0, pad, limit=android_px_max(1,available);
    if(depth>=16u) return 0;
    pad=horizontal?(int)(v->padding_left+v->padding_right):(int)(v->padding_top+v->padding_bottom);
    if((horizontal?v->width_mode:v->height_mode)==2u) return (int)(horizontal?v->width_px:v->height_px);
    if(android_px_container(v)) {
        int along=v->kind!=ANDROID_FRAME && v->kind!=ANDROID_SCROLL && (horizontal != !!v->vertical);
        for(size_t i=0;i<v->child_count;++i) {
            size_t child=android_text_view_index(g,v->children[i]); int c;
            if(child==SIZE_MAX) continue;
            c=android_px_measure(g,child,horizontal,android_px_max(1,limit-pad),depth+1u,failed);
            c+=horizontal?g->views[child].margin_left+g->views[child].margin_right:g->views[child].margin_top+g->views[child].margin_bottom;
            if(along)n+=c; else n=android_px_max(n,c);
        }
        return android_px_max(0,n+pad);
    }
    if(v->kind==ANDROID_SEEKBAR) return horizontal?android_px_max(0,240+(int)pad):android_px_max(24,(int)pad+16);
    {
        char label[2100], locale[6]; android_text_metrics m={0}; android_text_options o;
        android_px_label(v,label,sizeof(label));
        o=android_px_text_options(g,v,label,horizontal?640:android_px_max(1,available-(int)v->padding_left-(int)v->padding_right),480);
        android_px_locale(g,locale); if(locale[0] && locale[1]) o.locale=locale;
        /* Long lists measure the same labels for every picture. */
        uint64_t key=UINT64_C(1469598103934665603); int side=horizontal!=0;
        for(const char *p=label;*p;++p) key=(key^(unsigned char)*p)*UINT64_C(1099511628211);
        key=(key^(uint64_t)(uint32_t)o.max_width)*UINT64_C(1099511628211);
        key=(key^(uint64_t)(uint32_t)(o.font_px*64.0f))*UINT64_C(1099511628211);
        key=(key^((uint64_t)v->kind<<8|(uint64_t)o.bold<<1|(uint64_t)o.single_line))*UINT64_C(1099511628211)+(uint64_t)(uint32_t)pad+1u;
        if(v->measured[side].key==key) return v->measured[side].value;
        if(!android_text_measure(&o,&m)) { *failed=1; return android_px_max(pad,1); }
        n=android_px_round(horizontal?m.width:m.height)+pad;
        if(v->kind==ANDROID_BUTTON || v->kind==ANDROID_EDIT || v->kind==ANDROID_TOGGLE || v->kind==ANDROID_SWITCH) n+=horizontal?16:8;
        v->measured[side].key=key; v->measured[side].value=android_px_max(n,1);
        return v->measured[side].value;
    }
}
static void android_px_text(guest_machine *g,const struct android_view *v,android_px_rect text,android_px_rect clip,uint32_t fg,uint32_t *scratch,int *failed)
{
    char label[2100], locale[6]; android_text_options o; android_px_rect frame={0,0,640,480};
    android_px_rect visible=android_px_intersect(android_px_intersect(text,clip),frame);
    if(visible.w<=0 || visible.h<=0) return;
    android_px_label(v,label,sizeof(label)); o=android_px_text_options(g,v,label,text.w,text.h);
    android_px_locale(g,locale); if(locale[0] && locale[1]) o.locale=locale;
    memcpy(scratch,g->view_pixels,sizeof(g->view_pixels));
    if(!android_text_draw(&o,scratch,640,480,640,text.x,text.y,(unsigned)text.w,(unsigned)text.h,fg)) { *failed=1; return; }
    for(int y=visible.y;y<visible.y+visible.h;++y)
        memcpy(&g->view_pixels[y*640+visible.x],&scratch[y*640+visible.x],(size_t)visible.w*sizeof(uint32_t));
}
static void android_px_layout(guest_machine *g,size_t index,android_px_rect box,android_px_rect clip,uint32_t fg,uint32_t bg,uint32_t *scratch,unsigned depth,int *failed)
{
    struct android_view *v=&g->views[index]; android_px_rect visible,inner;
    if(depth>=16u || box.w<=0 || box.h<=0) return;
    visible=android_px_intersect(box,clip);
    if(v->has_foreground) fg=v->foreground;
    if(v->has_background) bg=v->background;
    if(v->has_background) android_px_fill(g,box,clip,bg);
    if(visible.w<=0 || visible.h<=0) return;
    v->x=(unsigned)visible.x; v->y=(unsigned)visible.y; v->width=(unsigned)visible.w; v->height=(unsigned)visible.h;
    inner.x=box.x+(int)v->padding_left; inner.y=box.y+(int)v->padding_top;
    inner.w=android_px_max(0,box.w-(int)v->padding_left-(int)v->padding_right);
    inner.h=android_px_max(0,box.h-(int)v->padding_top-(int)v->padding_bottom);
    if(android_px_container(v)) {
        int vertical=v->kind==ANDROID_FRAME || v->kind==ANDROID_SCROLL || v->vertical, main_size=vertical?inner.h:inner.w, used=0,cursor=0;
        int *bases=(int *)calloc(v->child_count+1u,sizeof(*bases)); float weight=0, remaining_weight; int remaining;
        if(!bases) { *failed=1; return; }
        for(size_t i=0;i<v->child_count;++i) {
            size_t ci=android_text_view_index(g,v->children[i]); struct android_view *c; int available;
            if(ci==SIZE_MAX) continue; c=&g->views[ci];
            available=android_px_max(1,inner.w-c->margin_left-c->margin_right);
            if(c->width_mode==2u) available=android_px_min(available,(int)c->width_px);
            else if(c->width_mode==0u) available=android_px_min(available,android_px_measure(g,ci,1,available,depth+1,failed));
            bases[i]=android_px_measure(g,ci,!vertical,available,depth+1,failed);
            bases[i]+=vertical?c->margin_top+c->margin_bottom:c->margin_left+c->margin_right;
            used+=bases[i]; weight+=c->weight;
        }
        remaining=android_px_max(0,main_size-used); remaining_weight=weight;
        if(v->kind==ANDROID_SCROLL) {
            v->scroll_range=android_px_max(0,used-inner.h);
            v->scroll_y=android_px_max(0,android_px_min(v->scroll_y,v->scroll_range));
            cursor=-v->scroll_y;
        }
        if(!vertical && weight==0 && v->gravity) {
            unsigned align=android_resolve_horizontal_gravity(v->gravity,v->rtl)&7u;
            if(align==1u) cursor=remaining/2;
            else if((!v->rtl && align==5u)||(v->rtl && align==3u)) cursor=remaining;
        }
        for(size_t i=0;i<v->child_count;++i) {
            size_t ci=android_text_view_index(g,v->children[i]); struct android_view *c; int main,cross,cross_limit,before,after; android_px_rect child;
            if(ci==SIZE_MAX) continue; c=&g->views[ci]; main=bases[i];
            if(c->weight>0 && remaining_weight>0) { int add=(int)(remaining*c->weight/remaining_weight+0.5f); add=android_px_min(add,remaining); main+=add; remaining-=add; remaining_weight-=c->weight; }
            /* A scroll view gets the room that is left, not all of its content. */
            if(vertical && c->kind==ANDROID_SCROLL) main=android_px_max(0,android_px_min(main,main_size-cursor));
            before=vertical?c->margin_top:(v->rtl?c->margin_right:c->margin_left);
            after=vertical?c->margin_bottom:(v->rtl?c->margin_left:c->margin_right);
            cross_limit=android_px_max(0,(vertical?inner.w:inner.h)-(vertical?c->margin_left+c->margin_right:c->margin_top+c->margin_bottom));
            cross=(vertical?c->width_mode:c->height_mode)==1u?cross_limit:
                android_px_measure(g,ci,vertical,vertical?cross_limit:android_px_max(1,main-before-after),depth+1,failed);
            cross=android_px_min(cross,cross_limit);
            child.w=vertical?cross:android_px_max(0,main-before-after);
            child.h=vertical?android_px_max(0,main-before-after):cross;
            child.x=inner.x+(vertical?(v->rtl?inner.w-c->margin_right-child.w:c->margin_left):(v->rtl?inner.w-cursor-before-child.w:cursor+before));
            child.y=inner.y+(vertical?cursor+before:c->margin_top);
            if(vertical && v->gravity) {
                unsigned align=android_resolve_horizontal_gravity(v->gravity,v->rtl)&7u;
                if(align==1u) child.x=inner.x+c->margin_left+(cross_limit-child.w)/2;
                else if(align==3u) child.x=inner.x+c->margin_left;
                else if(align==5u) child.x=inner.x+inner.w-c->margin_right-child.w;
            }
            if(v->kind!=ANDROID_FRAME) cursor+=main;
            android_px_layout(g,ci,child,android_px_intersect(visible,inner),fg,bg,scratch,depth+1,failed);
        }
        free(bases);
        if(v->kind==ANDROID_SCROLL && v->scroll_range>0) {
            int thumb=android_px_max(12,(int)((int64_t)inner.h*inner.h/(inner.h+v->scroll_range)));
            int at=(int)((int64_t)(inner.h-thumb)*v->scroll_y/v->scroll_range);
            android_px_fill(g,(android_px_rect){inner.x+inner.w-4,inner.y+at,4,thumb},visible,fg);
        }
    } else if(v->kind==ANDROID_SEEKBAR) {
        int start=inner.x+8,end=inner.x+inner.w-8,mid=inner.y+inner.h/2,knob;
        if(end<=start) return;
        v->track_start=(unsigned)android_px_max(0,start); v->track_end=(unsigned)android_px_max(0,end);
        knob=start;
        if(v->maximum>v->minimum) knob=start+(int)((int64_t)(end-start)*(v->progress-v->minimum)/(v->maximum-v->minimum));
        android_px_fill(g,(android_px_rect){start,mid-1,end-start,3},visible,fg);
        android_px_fill(g,(android_px_rect){knob-3,mid-5,7,11},visible,fg);
    } else {
        if(v->kind==ANDROID_BUTTON || v->kind==ANDROID_EDIT || v->kind==ANDROID_SWITCH || v->kind==ANDROID_TOGGLE) {
            android_px_fill(g,(android_px_rect){box.x,box.y,box.w,1},visible,fg);
            android_px_fill(g,(android_px_rect){box.x,box.y+box.h-1,box.w,1},visible,fg);
            android_px_fill(g,(android_px_rect){box.x,box.y,1,box.h},visible,fg);
            android_px_fill(g,(android_px_rect){box.x+box.w-1,box.y,1,box.h},visible,fg);
            if(inner.w>4) { inner.x+=2; inner.w-=4; }
        }
        android_px_text(g,v,inner,visible,fg,scratch,failed);
    }
}
static xxemul_status android_pixel_publish(guest_machine *g,xxemul_devices *devices)
{
    size_t root=android_text_view_index(g,g->content_view); android_px_rect screen={0,0,640,480};
    xxemul_video_frame frame={0}; uint32_t *scratch; int failed=0;
    if(root==SIZE_MAX) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    scratch=(uint32_t *)malloc(sizeof(g->view_pixels)); if(!scratch) return XXEMUL_STATUS_OUT_OF_MEMORY;
    for(size_t i=0;i<g->view_count;++i) g->views[i].width=g->views[i].height=0;
    android_update_colors(g);
    for(size_t i=0;i<640u*480u;++i) g->view_pixels[i]=0xffaaaaaau;
    android_px_layout(g,root,screen,screen,0xff000000u,0xffaaaaaau,scratch,0,&failed);
    free(scratch);
    if(failed) { snprintf(g->error,sizeof(g->error),"Android text layout or rendering failed"); return XXEMUL_STATUS_IO_ERROR; }
    frame.format=XXEMUL_VIDEO_ARGB32; frame.width=640; frame.height=480; frame.stride=640u*4u;
    frame.aspect_width=4; frame.aspect_height=3; frame.pixels=g->view_pixels;
    return xxemul_devices_publish_frame(devices,&frame);
}
