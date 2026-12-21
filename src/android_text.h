/* SPDX-License-Identifier: MIT */
#ifndef CX_ANDROID_TEXT_H
#define CX_ANDROID_TEXT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct android_text_options {
    const char *utf8;             /* UTF-8 text, including newlines */
    const char *font_family;      /* UTF-8; NULL selects Roboto */
    const char *font_file;        /* UTF-8 optional private font file; NULL tries fonts/Roboto-Regular.ttf beside executable */
    const char *locale;           /* BCP-47; NULL selects en-US */
    float font_px;                /* physical pixels, after sp scaling */
    float max_width;              /* physical pixels, positive */
    float max_height;             /* physical pixels, positive */
    unsigned rtl : 1;
    unsigned bold : 1;
    unsigned single_line : 1;
    unsigned alignment : 2;       /* 0=start, 1=center, 2=end */
} android_text_options;
typedef struct android_text_metrics {
    float width, height, ascent, descent;
    unsigned line_count;
} android_text_metrics;
/* Return 1 on success. Metrics and drawing share the same DirectWrite layout. */
int android_text_measure(const android_text_options *options, android_text_metrics *metrics);
/* Paint into a clipped physical-pixel rectangle. Pixels are 0xAARRGGBB; stride
 * is measured in pixels. The caller owns the framebuffer and initial contents. */
int android_text_draw(const android_text_options *options, uint32_t *pixels,
                      unsigned framebuffer_width, unsigned framebuffer_height,
                      unsigned stride, int x, int y, unsigned width,
                      unsigned height, uint32_t argb);
#ifdef __cplusplus
}
#endif
#endif
