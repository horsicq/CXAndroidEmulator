/* SPDX-License-Identifier: MIT */
#include "android_test_helpers.h"
#include <stdio.h>
#define CHECK(x) do { if(!(x)) { fprintf(stderr,"android_advanced:%d: %s\n",__LINE__,#x); return 1; } } while(0)
#define MESSAGE 0x7f040000u
#define NAME 0x7f040001u
#define CONFIRM 0x7f040002u
#define ACTION 0x7f040003u
#define BASIC 0x7f040005u
#define DETAIL 0x7f040006u
#define TURBO 0x7f040007u
#define BADGE 0x7f040008u
static int run(const char *path,const char *locale,const char *greeting,const char *name,int interact) {
 guest_options o={0}; char error[512]={0}; uint64_t steps,before; guest_result state=GUEST_RUNNING; xxemul_video_frame f; xxemul_input_event e={0}; android_test_view m,n,c,b,basic,detail,turbo,badge;
 o.path=path; o.enable_display=1; o.resource_locale=locale; guest_machine *g=guest_open(&o,NULL,NULL,error,sizeof(error)); if(!g) fprintf(stderr,"%s\n",error); CHECK(g);
 for(int i=0;i<8 && state==GUEST_RUNNING;++i) state=guest_run(g,100000,&steps); if(state==GUEST_FAILED) fprintf(stderr,"%s\n",guest_error(g)); CHECK(state==GUEST_WAITING);
 xxemul_devices *d=xxemul_devices_create(); CHECK(d); CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f));
 CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,greeting)); CHECK(test_view(g,NAME,NULL,&n) && !strcmp(n.text,name));
 CHECK(test_view(g,BADGE,NULL,&badge) && !strcmp(badge.text,"SDK base"));
 CHECK(test_view(g,BASIC,NULL,&basic) && basic.checked); CHECK(test_view(g,DETAIL,NULL,&detail) && !detail.checked);
 CHECK(test_view(g,TURBO,NULL,&turbo) && !turbo.checked); CHECK(test_view(g,CONFIRM,NULL,&c)); CHECK(test_view(g,ACTION,NULL,&b));
 before=test_frame_hash(&f);
 if(interact==1) {
  CHECK(test_click(g,&n)); e.type=XXEMUL_INPUT_KEY; e.key=4; e.pressed=1; e.modifiers=XXEMUL_MOD_CTRL; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK);
  memset(&e,0,sizeof(e)); e.type=XXEMUL_INPUT_TEXT; for(const char *p="Ada";*p;++p) { e.codepoint=(unsigned char)*p; CHECK(guest_device_input(g,&e)==XXEMUL_STATUS_OK); }
  CHECK(test_click(g,&c)); CHECK(test_click(g,&detail)); CHECK(test_click(g,&turbo));
  CHECK(test_view(g,NAME,NULL,&n) && !strcmp(n.text,"Ada")); CHECK(test_view(g,CONFIRM,NULL,&c) && c.checked);
  CHECK(test_view(g,DETAIL,NULL,&detail) && detail.checked); CHECK(test_view(g,BASIC,NULL,&basic) && !basic.checked); CHECK(test_view(g,TURBO,NULL,&turbo) && turbo.checked);
  CHECK(test_click(g,&b)); CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,"Checked: Ada / Detail / Turbo"));
  CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(test_frame_hash(&f)!=before);
  CHECK(test_view(g,ACTION,NULL,&b)); for(int i=0;i<20;++i) CHECK(test_click(g,&b));
 } else if(interact==2) {
  CHECK(!strcmp(basic.text,"Einfach") && !strcmp(detail.text,"Details"));
  CHECK(test_click(g,&detail)); CHECK(test_click(g,&turbo)); CHECK(test_click(g,&b));
  CHECK(test_view(g,DETAIL,NULL,&detail) && detail.checked); CHECK(test_view(g,TURBO,NULL,&turbo) && turbo.checked);
  CHECK(test_view(g,MESSAGE,NULL,&m) && !strcmp(m.text,"Hello: Gast / Detail / Turbo"));
  CHECK(guest_publish_video(g,d)==XXEMUL_STATUS_OK && xxemul_devices_get_frame(d,&f)); CHECK(test_frame_hash(&f)!=before);
 }
 xxemul_devices_destroy(d); guest_close(g); return 0;
}
int main(int argc,char **argv) {
 CHECK(argc==2); CHECK(!run(argv[1],NULL,"Hello from CXAndroidEmulator!","Guest",1)); CHECK(!run(argv[1],"de-DE","Hallo aus Deutschland!","Gast",2));
 CHECK(!run(argv[1],"fr","Bonjour depuis CXAndroidEmulator!","Invite",0)); CHECK(!run(argv[1],"es","Hello from CXAndroidEmulator!","Guest",0));
 { guest_options o={0}; char error[128]={0}; o.path=argv[1]; o.resource_locale="de-XYZ"; CHECK(!guest_open(&o,NULL,NULL,error,sizeof(error))); CHECK(strstr(error,"Invalid locale")); } return 0;
}
