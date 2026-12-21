/* SPDX-License-Identifier: MIT */
#include "../src/android_direction.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "android-direction:%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static const char rtl_codes[][2] = {
        {'a', 'r'}, {'f', 'a'}, {'h', 'e'}, {'i', 'w'}, {'u', 'r'},
        {'p', 's'}, {'s', 'd'}, {'u', 'g'}, {'y', 'i'}, {'d', 'v'}
    };
    static const char ltr_codes[][2] = {
        {'e', 'n'}, {'d', 'e'}, {'f', 'r'}, {'z', 'h'}, {'a', 'm'}
    };
    size_t i;

    for (i = 0; i < sizeof(rtl_codes) / sizeof(rtl_codes[0]); ++i) {
        CHECK(android_locale_is_rtl(rtl_codes[i]));
        CHECK(android_locale_is_rtl((const char[]){
            (char)(rtl_codes[i][0] & (char)~0x20),
            (char)(rtl_codes[i][1] & (char)~0x20)
        }));
    }
    for (i = 0; i < sizeof(ltr_codes) / sizeof(ltr_codes[0]); ++i)
        CHECK(!android_locale_is_rtl(ltr_codes[i]));
    CHECK(!android_locale_is_rtl(NULL));

    CHECK(android_resolve_horizontal_gravity(0x00800003u, 0) == 3u);
    CHECK(android_resolve_horizontal_gravity(0x00800003u, 1) == 5u);
    CHECK(android_resolve_horizontal_gravity(0x00800005u, 0) == 5u);
    CHECK(android_resolve_horizontal_gravity(0x00800005u, 1) == 3u);
    CHECK(android_resolve_horizontal_gravity(3u, 1) == 3u);
    CHECK(android_resolve_horizontal_gravity(5u, 0) == 5u);
    CHECK(android_resolve_horizontal_gravity(1u, 1) == 1u);
    CHECK(android_resolve_horizontal_gravity(0x00800003u | 0x30u, 1) == (5u | 0x30u));
    return 0;
}
