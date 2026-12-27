/* SPDX-License-Identifier: MIT */
/* Exercise XML direction inheritance and actual container placement. */
#include "../src/guest.c"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "locale-layout:%d: %s\n", __LINE__, #x); return 1; } } while (0)

static int check_gravity(int rtl, unsigned gravity, unsigned expected_x)
{
    guest_machine *g = calloc(1, sizeof(*g));
    CHECK(g);
    CHECK(android_reserve_views(g, 2u));
    g->view_count = 2;
    g->views[0].kind = ANDROID_LINEAR; g->views[0].vertical = 1;
    g->views[0].rtl = rtl; g->views[0].gravity = gravity;
    CHECK(android_view_child(&g->views[0], 2));
    g->views[1].reference = 2; g->views[1].kind = ANDROID_TEXT;
    g->views[1].width_mode = 2; g->views[1].width_px = 80;
    strcpy(g->views[1].text, "Hello");
    android_styled_layout(g, 0, 0, 0, 80, 25, 0);
    CHECK(g->views[1].x == expected_x);
    android_view_free(&g->views[0]);
    free(g->views);
    free(g);
    return 0;
}
int main(void)
{
    xx_apk_resource_config config = {0};
    struct android_layout_reader reader = {0};
    xx_apk_xml_attribute ltr = {"layoutDirection", NULL, 0x10, 0, NULL};
    xx_apk_xml_attribute locale = {"layoutDirection", NULL, 0x10, 3, NULL};
    config.language[0] = 'a'; config.language[1] = 'r'; reader.config = &config;
    CHECK(android_layout_element(&reader, true, "LinearLayout", NULL, 0));
    CHECK(reader.nodes[0].rtl);
    CHECK(android_layout_element(&reader, true, "LinearLayout", &ltr, 1));
    CHECK(!reader.nodes[1].rtl);
    CHECK(android_layout_element(&reader, true, "TextView", &locale, 1));
    CHECK(reader.nodes[2].rtl);
    CHECK(android_layout_element(&reader, false, "TextView", NULL, 0));
    CHECK(android_layout_element(&reader, true, "TextView", NULL, 0));
    CHECK(!reader.nodes[3].rtl);
    CHECK(!check_gravity(0, 0x00800003u, 0));
    CHECK(!check_gravity(0, 0x00800005u, 560));
    CHECK(!check_gravity(1, 0x00800003u, 560));
    CHECK(!check_gravity(1, 0x00800005u, 0));
    return 0;
}
