/* SPDX-License-Identifier: MIT */
#include "guest_machine.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "rtl-margins:%d: %s\n", __LINE__, #x); return 1; } } while (0)
typedef struct { unsigned x, y, w, h; } rect;
static int geometry(guest_machine *g, uint32_t id, rect *r)
{
    return guest_android_view_geometry(g, id, &r->x, &r->y, &r->w, &r->h);
}
int main(int argc, char **argv)
{
    guest_options options = {0}; char error[512] = {0}; guest_result state = GUEST_RUNNING;
    uint64_t steps; rect wrap, panel, first, second, nested, nested_first, nested_second, negative;
    CHECK(argc == 2);
    options.path = argv[1]; options.enable_display = 1; options.resource_density = 1.0f;
    guest_machine *guest = guest_open(&options, NULL, NULL, error, sizeof(error));
    if (!guest) fprintf(stderr, "%s\n", error);
    CHECK(guest);
    for (int i = 0; i < 8 && state == GUEST_RUNNING; ++i) state = guest_run(guest, 100000, &steps);
    if (state == GUEST_FAILED) fprintf(stderr, "%s\n", guest_error(guest));
    CHECK(state == GUEST_WAITING);
    xxemul_devices *devices = xxemul_devices_create(); xxemul_video_frame frame;
    CHECK(devices && guest_publish_video(guest, devices) == XXEMUL_STATUS_OK && xxemul_devices_get_frame(devices, &frame));
    CHECK(geometry(guest, 0x7f080000u, &wrap));
    CHECK(geometry(guest, 0x7f080001u, &panel));
    CHECK(geometry(guest, 0x7f080002u, &first));
    CHECK(geometry(guest, 0x7f080003u, &second));
    CHECK(geometry(guest, 0x7f080004u, &nested));
    CHECK(geometry(guest, 0x7f080005u, &nested_first));
    CHECK(geometry(guest, 0x7f080006u, &nested_second));
    CHECK(geometry(guest, 0x7f080007u, &negative));
    /* A horizontal RTL LinearLayout lays out its first child at the right,
       then honors the second child's start margin on its right edge. */
    CHECK(first.x + first.w == panel.x + panel.w);
    CHECK(second.x + second.w + 8u == first.x);
    CHECK(first.w == 64u && second.w == 64u);
    /* The second child's end margin precedes the next child; the nested
       horizontal layout inherits RTL from its parent. */
    CHECK(nested.x + nested.w + 4u == second.x);
    CHECK(nested_first.x + nested_first.w == nested.x + nested.w);
    CHECK(nested_second.x + nested_second.w == nested_first.x);
    /* The negative top margin overlaps its predecessor, while the negative
       left margin is clipped to the padded parent's visible content. */
    CHECK(negative.y < panel.y + panel.h);
    CHECK(negative.y + negative.h > panel.y);
    CHECK(negative.x == wrap.x);
    CHECK(negative.w == 136u);
    xxemul_devices_destroy(devices); guest_close(guest);
    return 0;
}
