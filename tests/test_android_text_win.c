/* SPDX-License-Identifier: MIT */
#include "android_text.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "text:%d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(int argc, char **argv)
{
    android_text_options o = {0}; android_text_metrics small, large, wrap, rtl, joined, unjoined;
    uint32_t pixels[160u*80u]; unsigned ink = 0;
    o.utf8 = "Hello world"; o.font_px = 12; o.max_width = 150; o.max_height = 80;
    if (argc > 1) o.font_file = argv[1];
    CHECK(android_text_measure(&o,&small));
    CHECK(small.width > 0 && small.height > 0 && small.ascent > 0 && small.descent > 0 && small.line_count == 1);
    o.font_px = 24; CHECK(android_text_measure(&o,&large));
    CHECK(large.width > small.width && large.height > small.height && large.ascent > small.ascent);
    o.utf8 = "Alpha beta gamma delta"; o.max_width = 60;
    CHECK(android_text_measure(&o,&wrap)); CHECK(wrap.line_count > 1);
    o.utf8 = "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9 123";
    o.rtl = 1; o.max_width = 150;
    CHECK(android_text_measure(&o,&rtl)); CHECK(rtl.width > 0 && rtl.line_count >= 1);
    /* ZWNJ disables joining, so these must shape to distinct glyph advances. */
    o.utf8="\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85";
    CHECK(android_text_measure(&o,&joined));
    o.utf8="\xd8\xb3\xe2\x80\x8c\xd9\x84\xe2\x80\x8c\xd8\xa7\xe2\x80\x8c\xd9\x85";
    CHECK(android_text_measure(&o,&unjoined)); CHECK(joined.width < unjoined.width);
    o.utf8 = "\xd8\xa7\xd9\x84\xd8\xb9\xd8\xb1\xd8\xa8\xd9\x8a\xd8\xa9 123";
    for (unsigned i=0; i<160u*80u; ++i) pixels[i]=0xffffffffu;
    CHECK(android_text_draw(&o,pixels,160,80,160,10,5,120,60,0xff000000u));
    for (unsigned y=0;y<80u;++y) for (unsigned x=0;x<160u;++x) {
        if (x<10 || x>=130 || y<5 || y>=65) CHECK(pixels[y*160u+x]==0xffffffffu);
        else if (pixels[y*160u+x]!=0xffffffffu) ++ink;
    }
    CHECK(ink > 0);
    o.utf8="\xff"; CHECK(!android_text_measure(&o,&rtl));
    return 0;
}
