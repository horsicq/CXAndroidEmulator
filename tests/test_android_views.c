/* SPDX-License-Identifier: MIT */
#include "android_test_helpers.h"
#include <stdio.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"android_views:%d: %s\n",__LINE__,#x); return 1; } } while(0)
int main(int argc,char **argv) {
 guest_options o={0}; char error[512]={0}; uint64_t steps,before; guest_result state=GUEST_RUNNING; xxemul_video_frame f; android_test_view message,button;
 CHECK(argc==2); o.path=argv[1]; o.enable_display=1; guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
 for(int i=0;i<8 && state==GUEST_RUNNING;++i) state=guest_run(g,100000,&steps); if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
 xxemul_devices *d=xxemul_devices_create(); CHECK(d); CHECK((guest_device_caps(g)&XXEMUL_DEVICE_MOUSE_ABSOLUTE)!=0);
 CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
 CHECK(test_view(g,0,"Hello from CXAndroidEmulator!",&message) && message.w && message.h);
 CHECK(test_view(g,0,"Change message",&button) && button.w && button.h);
 before=test_frame_hash(&f); CHECK(test_click(g,&button));
 CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
 CHECK(test_view(g,0,"Button clicked!",&message)); CHECK(test_frame_hash(&f)!=before);
 CHECK(guest_run(g,1,&steps)==GUEST_WAITING); xxemul_devices_destroy(d); guest_close(g); return 0;
}
