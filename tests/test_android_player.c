/* SPDX-License-Identifier: MIT */
/* Drive a music player APK as a user would: open a document or a folder from
 * --workdir, choose a song and listen. Usage:
 * player APK FOLDER FILE [folder] [seconds] [out.wav] [out.ppm] */
#include "android_test_helpers.h"
#include <xxemul/xxemul_audio.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "player:%d: %s\n", __LINE__, #x); show(g); return 1; } } while (0)

static void show(guest_machine *g)
{
    if (!g) return;
    fprintf(stderr, "guest error: %s\n", guest_error(g));
    for (size_t i = 0; i < guest_android_view_count(g) && i < 40u; ++i) {
        android_test_view v;
        if (guest_android_view_info(g, i, &v.id, &v.text, &v.checked, &v.x, &v.y, &v.w, &v.h) && v.text[0])
            fprintf(stderr, "  view %u,%u %ux%u '%s'\n", v.x, v.y, v.w, v.h, v.text);
    }
}

static double now(void) { struct timespec t; timespec_get(&t, TIME_UTC); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static int click(guest_machine *g, xxemul_devices *d, const char *text)
{
    android_test_view view;
    guest_publish_video(g, d);
    for (int page = 0; page < 200; ++page) { /* scroll a long list to the entry */
        if (test_view(g, 0, text, &view) && view.w && view.h) return test_click(g, &view);
        xxemul_input_event e = {0};
        e.type = XXEMUL_INPUT_POINTER_ABSOLUTE; e.x = 320; e.y = 400;
        guest_device_input(g, &e);
        e.type = XXEMUL_INPUT_POINTER_WHEEL; e.x = 0; e.y = -360;
        guest_device_input(g, &e);
        guest_publish_video(g, d);
    }
    return 0;
}

static void picture(guest_machine *g, xxemul_devices *d, const char *path)
{
    xxemul_video_frame f;
    FILE *out = path && guest_publish_video(g, d) == XXEMUL_STATUS_OK && xxemul_devices_get_frame(d, &f) && f.format == XXEMUL_VIDEO_ARGB32 ? fopen(path, "wb") : NULL;
    if (!out) return;
    fprintf(out, "P6\n%u %u\n255\n", f.width, f.height);
    for (unsigned y = 0; y < f.height; ++y) for (unsigned x = 0; x < f.width; ++x) {
        uint32_t c = ((const uint32_t *)(const void *)((const uint8_t *)f.pixels + (size_t)y * f.stride))[x];
        fputc(c >> 16 & 255, out); fputc(c >> 8 & 255, out); fputc(c & 255, out);
    }
    fclose(out);
}

int main(int argc, char **argv)
{
    guest_options o = {0};
    char error[512] = {0};
    uint64_t steps;
    guest_result state = GUEST_RUNNING;
    guest_machine *g = NULL;
    int folder = argc > 4 && !strcmp(argv[4], "folder");
    double wanted = argc > 5 ? atof(argv[5]) : 2.0, start, deadline, first = 0.0;
    size_t heard = 0, loud = 0, need;
    int peak = 0;
    FILE *wav = NULL;
    CHECK(argc > 3);
    o.path = argv[1]; o.workdir = argv[2]; o.enable_display = 1;
    g = guest_open(&o, NULL, NULL, error, sizeof(error));
    if (!g) fprintf(stderr, "%s\n", error);
    CHECK(g);
    for (int i = 0; i < 20 && state == GUEST_RUNNING; ++i) state = guest_run(g, 100000, &steps);
    CHECK(state == GUEST_WAITING);
    xxemul_devices *d = xxemul_devices_create();
    CHECK(d);
    CHECK(click(g, d, folder ? "Open folder" : "Open document"));
    CHECK(click(g, d, folder ? "Use this folder" : argv[3]));
    for (deadline = now() + 10.0; now() < deadline;) {
        android_test_view v;
        state = guest_run(g, 10000, &steps);
        CHECK(state != GUEST_FAILED);
        guest_publish_video(g, d);
        if (state == GUEST_WAITING && test_view(g, 0, "Next song", &v) && test_view(g, 0, argv[3], &v)) break;
    }
    CHECK(click(g, d, argv[3]));
    if (argc > 6) wav = fopen(argv[6], "wb+");
    if (wav) for (int i = 0; i < 44; ++i) fputc(0, wav);
    need = (size_t)(wanted * XXEMUL_AUDIO_SAMPLE_RATE);
    for (start = now(), deadline = start + 50.0; heard < need && now() < deadline;) {
        int16_t pcm[1024];
        size_t frames;
        state = guest_run(g, 10000, &steps);
        CHECK(state != GUEST_FAILED);
        while (heard < need && (frames = guest_audio_read(g, pcm, 1024)) != 0) {
            if (!heard) first = now() - start;
            heard += frames;
            for (size_t i = 0; i < frames; ++i) {
                int level = pcm[i] < 0 ? -pcm[i] : pcm[i];
                if (level > peak) peak = level;
                loud += level > 64;
            }
            if (wav) fwrite(pcm, 2, frames, wav);
        }
    }
    printf("%.2f s of sound in %.2f s (first after %.2f s), peak %d, %zu%% audible\n", (double)heard / XXEMUL_AUDIO_SAMPLE_RATE,
           now() - start, first, peak, heard ? loud * 100u / heard : 0u);
    if (wav) {
        uint32_t bytes = (uint32_t)heard * 2u, head[11] = {0x46464952u, bytes + 36u, 0x45564157u, 0x20746d66u, 16u, 0x00010001u,
                                                         XXEMUL_AUDIO_SAMPLE_RATE, XXEMUL_AUDIO_SAMPLE_RATE * 2u, 0x00100002u, 0x61746164u, bytes};
        rewind(wav); fwrite(head, 4, 11, wav); fclose(wav);
    }
    picture(g, d, argc > 7 ? argv[7] : NULL);
    if (!heard) show(g);
    CHECK(heard >= need && peak > 64);
    CHECK(click(g, d, "Stop"));
    for (deadline = now() + 10.0, state = GUEST_RUNNING; state == GUEST_RUNNING && now() < deadline;) state = guest_run(g, 10000, &steps);
    CHECK(state == GUEST_WAITING);
    xxemul_devices_destroy(d);
    guest_close(g);
    return 0;
}
