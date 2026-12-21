/* SPDX-License-Identifier: MIT */
#include "android_test_helpers.h"
#include <stdio.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"android_xml_views:%d: %s\n",__LINE__,#x); return 1; } } while(0)
#define MESSAGE 0x7f040000u
#define NAME 0x7f040001u
#define CONFIRM 0x7f040002u
#define ACTION 0x7f040003u
int main(int argc,char **argv) {
 guest_options o={0}; char error[512]={0}; uint64_t steps,before; guest_result state=GUEST_RUNNING; xxemul_video_frame f; xxemul_input_event e={0}; android_test_view m,n,c,b;
 CHECK(argc==2); o.path=argv[1]; o.enable_display=1; guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
 for(int i=0;i<8 && state==GUEST_RUNNING;++i) state=guest_run(g,100000,&steps); if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
 xxemul_devices *d=xxemul_devices_create(); CHECK(d); CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
 CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,"Hello from CXAndroidEmulator!"));
 CHECK(test_view(g,NAME,NULL,&n) && !strcmp(n.text,"Guest")); CHECK(test_view(g,CONFIRM,NULL,&c) && !c.checked);
 CHECK(test_view(g,ACTION,NULL,&b) && !strcmp(b.text,"Change message")); before=test_frame_hash(&f);
 CHECK(test_click(g,&n)); e.type=XXEMUL_INPUT_KEY; e.key=4; e.pressed=1; e.modifiers=XXEMUL_MOD_CTRL; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
 memset(&e,0,sizeof(e)); e.type=XXEMUL_INPUT_TEXT; for(const char *p="Ada";*p;++p) { e.codepoint=(unsigned char)*p; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); }
 CHECK(test_click(g,&c)); CHECK(test_view(g,NAME,NULL,&n) && !strcmp(n.text,"Ada")); CHECK(test_view(g,CONFIRM,NULL,&c) && c.checked);
 CHECK(test_click(g,&b)); CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,"Checked: Ada"));
 CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(test_frame_hash(&f)!=before);
 CHECK(test_view(g,CONFIRM,NULL,&c) && test_click(g,&c)); CHECK(test_view(g,ACTION,NULL,&b) && test_click(g,&b));
 CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,"Hello: Ada"));
 xxemul_devices_destroy(d); guest_close(g); return 0;
}
