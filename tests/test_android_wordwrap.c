/* SPDX-License-Identifier: MIT */
/* Exercise measurement and painting together without depending on an APK. */
#include "../src/guest.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "wordwrap:%d: %s\n", __LINE__, #x); return 1; } } while (0)

static int check_case(const char *text, size_t width, int single_line,
                      const char *const *expected, size_t lines)
{
    guest_machine *g = calloc(1, sizeof(*g));
    struct android_view *view;
    size_t height;
    CHECK(g);
    CHECK(android_reserve_views(g, 1u));
    g->view_count = 1;
    view = &g->views[0];
    view->kind = ANDROID_TEXT;
    view->single_line = !!single_line;
    strcpy(view->text, text);
    for (size_t i = 0; i < 80u * 25u; ++i) g->view_cells[i * 2u] = ' ';
    height = android_natural_height(g, 0, width, 0);
    CHECK(height == lines);
    android_styled_layout(g, 0, 0, 0, width, height, 0);
    CHECK(view->height == lines * 19u);
    for (size_t y = 0; y < lines; ++y) {
        size_t len = strlen(expected[y]);
        CHECK(len <= width);
        for (size_t x = 0; x < width; ++x)
            CHECK(g->view_cells[(y * 80u + x) * 2u] == (x < len ? expected[y][x] : ' '));
    }
    free(g->views);
    free(g);
    return 0;
}

int main(void)
{
    static const char *const words[] = {"alpha", "beta"};
    static const char *const newline[] = {"first", "second", ""};
    static const char *const long_word[] = {"abcde", "fghij", "k"};
    static const char *const single[] = {"alpha b"};
    CHECK(!check_case("alpha beta", 7, 0, words, 2));
    CHECK(!check_case("first\nsecond\n", 8, 0, newline, 3));
    CHECK(!check_case("abcdefghijk", 5, 0, long_word, 3));
    CHECK(!check_case("alpha beta", 7, 1, single, 1));
    return 0;
}
