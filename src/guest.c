/* SPDX-License-Identifier: MIT */
#include "guest_machine.h"
#include "android_host.h"
#include "android_direction.h"

#include <xxfclib/formats/installer/apk/xx_apk.h>
#include <xxfclib/io/xx_io.h>
#include <xxfclib/memory/xx_memory.h>

#include <xxfclib/fs/xx_fs.h>
#include <xxfclib/strings/xx_string.h>
#include <xxfclib/threads/xx_threads.h>

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#define DEX_ACC_STATIC 0x0008u
#define ACTIVITY "Landroid/app/Activity;"
#define BUNDLE_ARGUMENT "(Landroid/os/Bundle;)V"
#define PRINT_STREAM "Ljava/io/PrintStream;"
#define STRING_ARGUMENT "[Ljava/lang/String;"
#define NATIVE_INSTRUCTION_LIMIT UINT64_C(100000)

enum launch_arguments { NO_ARGUMENTS, JAVA_ARGUMENTS, ACTIVITY_RECEIVER, ACTIVITY_BUNDLE };
enum android_view_kind { ANDROID_TEXT = 1, ANDROID_BUTTON, ANDROID_LINEAR, ANDROID_EDIT, ANDROID_CHECKBOX,
                         ANDROID_RADIO_GROUP, ANDROID_RADIO, ANDROID_TOGGLE, ANDROID_FRAME, ANDROID_SWITCH, ANDROID_SEEKBAR, ANDROID_SCROLL };

struct android_view {
    uint32_t reference, listener, id, editable, parent, checked_id, *children;
    size_t child_count, child_capacity;
    enum android_view_kind kind;
    int vertical, checked, minimum, maximum, progress;
    uint32_t foreground, background, foreground_id, background_id;
    unsigned padding, padding_top, padding_bottom, padding_left, padding_right, text_size, text_style, gravity;
    unsigned width_mode, height_mode, width_px, height_px;
    int margin_left, margin_top, margin_right, margin_bottom, margin_start, margin_end;
    unsigned has_margin_start : 1, has_margin_end : 1, rtl : 1;
    float weight;
    unsigned has_foreground : 1, has_background : 1, match_width : 1, clickable : 1, focusable : 1, single_line : 1;
    unsigned x, y, width, height, track_start, track_end;
    char text[1024];
    char text_on[1024], text_off[1024];
    int scroll_y, scroll_range; /* ANDROID_SCROLL */
    int action; /* a view of the document picker, not of the guest */
    char *path;
    struct { uint64_t key; int value; } measured[2]; /* last text size, by direction */
};

struct app_state;

struct launch_method {
    size_t index;
    enum launch_arguments arguments;
};

struct guest_machine {
    xxemul_dex_program *program;
    xxemul_dex_vm *vm;
    xapkemul_android_host *host;
    guest_output output;
    void *output_context;
    struct launch_method launches[4];
    size_t launch_count;
    size_t next_launch;
    uint32_t argv;
    uint32_t activity;
    uint32_t stdout_ref;
    uint32_t stderr_ref;
    int exit_code;
    guest_result state;
    char error[512];
    struct android_view *views;
    size_t view_count, view_capacity, view_hint;
    uint32_t content_view;
    uint8_t view_cells[80u * 25u * 2u];
    uint32_t view_foreground[80u * 25u], view_background[80u * 25u];
    uint8_t view_text_size[80u * 25u], view_bold[80u * 25u];
    uint32_t view_pixels[640u * 480u];
    int styled, enhanced_layout;
    int interactive, smoke_test;
    int pointer_x, pointer_y;
    uint32_t pressed_view, focused_view;
    int edit_select_all;
    struct app_state *app;
    uint32_t scroll_view; /* dragged */
    int scroll_from;
    char *apk_path;
    xx_apk_resource_config resource_config;
    uint32_t theme_id;
    double density;
};

static size_t android_text_view_index(const guest_machine *guest, uint32_t reference)
{
    /* Trees are walked in the order in which they were made. */
    size_t hint = guest->view_hint;
    if (!reference) return SIZE_MAX;
    for (size_t n = 0; n < guest->view_count; ++n) {
        size_t i = hint + n < guest->view_count ? hint + n : (hint + n) % guest->view_count;
        if (guest->views[i].reference != reference) continue;
        ((guest_machine *)guest)->view_hint = i;
        return i;
    }
    return SIZE_MAX;
}

static int android_reserve_views(guest_machine *guest, size_t count)
{
    size_t capacity = guest->view_capacity ? guest->view_capacity : 16u;
    struct android_view *views;
    if (count > 65536u) return 0;
    while (capacity < count) capacity *= 2u;
    if (capacity == guest->view_capacity) return 1;
    views = realloc(guest->views, capacity * sizeof(*views));
    if (!views) return 0;
    memset(views + guest->view_capacity, 0, (capacity - guest->view_capacity) * sizeof(*views));
    guest->views = views;
    guest->view_capacity = capacity;
    return 1;
}

static size_t android_view_new(guest_machine *guest, uint32_t reference)
{
    size_t index = 0;
    while (index < guest->view_count && guest->views[index].reference) ++index;
    if (index == guest->view_count) {
        if (!android_reserve_views(guest, index + 1u)) return SIZE_MAX;
        ++guest->view_count;
    }
    memset(&guest->views[index], 0, sizeof(guest->views[index]));
    guest->views[index].reference = reference;
    return index;
}

static void android_view_free(struct android_view *view)
{
    free(view->children);
    free(view->path);
    memset(view, 0, sizeof(*view));
}

static int android_view_child(struct android_view *parent, uint32_t child)
{
    if (parent->child_count == parent->child_capacity) {
        size_t capacity = parent->child_capacity ? parent->child_capacity * 2u : 8u;
        uint32_t *children = realloc(parent->children, capacity * sizeof(*children));
        if (!children) return 0;
        parent->children = children;
        parent->child_capacity = capacity;
    }
    parent->children[parent->child_count++] = child;
    return 1;
}

static int android_view_attach(guest_machine *guest, uint32_t parent, uint32_t child)
{
    size_t p = android_text_view_index(guest, parent), c = android_text_view_index(guest, child);
    if (p == SIZE_MAX || c == SIZE_MAX || !android_view_child(&guest->views[p], child)) return 0;
    guest->views[c].parent = parent;
    return 1;
}

/* Text longer than a view holds ends at a whole character. */
static void android_view_text(struct android_view *view, const char *text)
{
    size_t length = strlen(text);
    if (length >= sizeof(view->text)) {
        length = sizeof(view->text) - 1u;
        while (length && ((unsigned char)text[length] & 0xc0u) == 0x80u) --length;
    }
    memcpy(view->text, text, length);
    view->text[length] = 0;
}

static int android_container(const struct android_view *view)
{
    return view->kind == ANDROID_LINEAR || view->kind == ANDROID_RADIO_GROUP || view->kind == ANDROID_FRAME || view->kind == ANDROID_SCROLL;
}

static size_t android_editable_index(const guest_machine *guest, uint32_t reference)
{
    for (size_t i = 0; i < guest->view_count; ++i)
        if (guest->views[i].editable == reference && reference) return i;
    return SIZE_MAX;
}

static uint32_t android_find_view_id(const guest_machine *guest, size_t index, uint32_t id, unsigned depth)
{
    const struct android_view *view;
    if (index >= guest->view_count || !id || depth >= 16u) return 0;
    view = &guest->views[index];
    if (view->id == id) return view->reference;
    for (size_t i = 0; i < view->child_count; ++i) {
        size_t child = android_text_view_index(guest, view->children[i]);
        uint32_t found = android_find_view_id(guest, child, id, depth + 1u);
        if (found) return found;
    }
    return 0;
}

/* A bounded layout tree. XML and resource decoding belong to xxfclib; this
 * consumer supports only the view classes and attributes modeled below. */
struct android_layout_node {
    enum android_view_kind kind;
    uint32_t id, checked_id;
    int parent, vertical, checked, minimum, maximum, progress;
    uint32_t foreground, background, foreground_id, background_id;
    unsigned padding, padding_top, padding_bottom, padding_left, padding_right, text_size, text_style, gravity;
    unsigned width_mode, height_mode, width_px, height_px;
    int margin_left, margin_top, margin_right, margin_bottom, margin_start, margin_end;
    unsigned has_margin_start : 1, has_margin_end : 1, rtl : 1;
    float weight;
    unsigned has_foreground : 1, has_background : 1, match_width : 1, clickable : 1, focusable : 1, single_line : 1;
    char text[1024];
    char text_on[1024], text_off[1024];
};
struct android_layout_reader {
    xx_apk *apk;
    const xx_apk_resource_config *config;
    uint32_t theme_id;
    double density;
    struct android_layout_node nodes[16];
    size_t count, depth;
    size_t stack[16];
};

static bool android_layout_text(struct android_layout_reader *reader, const xx_apk_xml_attribute *attr, char *out, size_t capacity)
{
    size_t length;
    if (attr->type == 1u) return xx_apk_resolve_resource_string_for_config(reader->apk, attr->data, reader->config, out, capacity);
    if (attr->type != 3u || !attr->text) return false;
    length = strlen(attr->text);
    if (length >= capacity) return false;
    memcpy(out, attr->text, length + 1u);
    return true;
}

static bool android_style_value(struct android_layout_reader *reader, struct android_layout_node *node,
                                const char *name, uint8_t type, uint32_t data)
{
    xx_apk_resource_value value = {type, data};
    char text[1024];
    if ((!strcmp(name, "textColor") || !strcmp(name, "background")) && type == 1u) {
        uint32_t color;
        if (!xx_apk_resolve_color_for_state(reader->apk, data, reader->config, reader->theme_id, XX_APK_COLOR_STATE_ENABLED, &color)) return false;
        if (!strcmp(name, "textColor")) { node->foreground = color; node->foreground_id = data; node->has_foreground = 1u; }
        else { node->background = color; node->background_id = data; node->has_background = 1u; }
        return true;
    }
    if (type == 2u) {
        if (!reader->theme_id || !xx_apk_resolve_style_attribute_for_config(reader->apk, reader->theme_id, data, reader->config, &value, text, sizeof(text)) || value.type == 2u) return false;
    } else if (type == 1u && !xx_apk_resolve_resource_value_for_config(reader->apk, data, reader->config, &value, text, sizeof(text))) return false;
    if (!strcmp(name, "textColor") || !strcmp(name, "background")) {
        if (value.type < 0x1cu || value.type > 0x1fu) return false;
        if (!strcmp(name, "textColor")) { node->foreground = value.data; node->has_foreground = 1u; }
        else { node->background = value.data; node->has_background = 1u; }
        if (value.type == 0x1du) { if (!strcmp(name, "textColor")) node->foreground |= 0xff000000u; else node->background |= 0xff000000u; }
    } else if (!strcmp(name, "textSize")) { double px; if (!xx_apk_dimension_to_pixels(&value,reader->density,reader->density,&px) || px < 0 || px > 4096) return false; node->text_size = (unsigned)(px + 0.5); }
    else if (!strcmp(name, "textStyle")) { if (value.type != 0x10u && value.type != 0x11u) return false; node->text_style = value.data; }
    else if (!strcmp(name, "gravity")) { if (value.type != 0x10u && value.type != 0x11u) return false; node->gravity = value.data; }
    else if (!strcmp(name, "padding") || !strcmp(name, "paddingTop") || !strcmp(name, "paddingBottom") || !strcmp(name, "paddingLeft") || !strcmp(name, "paddingRight") || !strncmp(name, "layout_margin", 13u)) {
        double pixels; int n; int is_margin = !strncmp(name,"layout_margin",13u);
        if (!xx_apk_dimension_to_pixels(&value, reader->density, reader->density, &pixels) || pixels < (is_margin ? -4096 : 0) || pixels > 4096) return false;
        n = (int)(pixels < 0 ? pixels - 0.5 : pixels + 0.5);
        if (!strcmp(name,"layout_margin")) node->margin_top = node->margin_bottom = node->margin_left = node->margin_right = n;
        else if (!strcmp(name,"layout_marginTop")) node->margin_top = n;
        else if (!strcmp(name,"layout_marginBottom")) node->margin_bottom = n;
        else if (!strcmp(name,"layout_marginLeft")) node->margin_left = n;
        else if (!strcmp(name,"layout_marginRight")) node->margin_right = n;
        else if (!strcmp(name,"layout_marginStart")) { node->margin_start = n; node->has_margin_start = 1u; }
        else if (!strcmp(name,"layout_marginEnd")) { node->margin_end = n; node->has_margin_end = 1u; }
        else if (!strncmp(name,"layout_margin",13u)) return false;
        else if (!strcmp(name,"padding")) node->padding = node->padding_top = node->padding_bottom = node->padding_left = node->padding_right = n;
        else if (!strcmp(name,"paddingTop")) node->padding_top = n;
        else if (!strcmp(name,"paddingBottom")) node->padding_bottom = n;
        else if (!strcmp(name,"paddingLeft")) node->padding_left = n;
        else node->padding_right = n;
    }
    else return false;
    return true;
}

static bool android_layout_element(void *context, bool start, const char *name,
                                   const xx_apk_xml_attribute *attrs, size_t count)
{
    struct android_layout_reader *reader = context;
    struct android_layout_node *node;
    if (!start) {
        if (!reader->depth) return false;
        --reader->depth;
        return true;
    }
    if (!name || reader->count == 16u || reader->depth == 16u) return false;
    node = &reader->nodes[reader->count];
    if (!strcmp(name, "LinearLayout")) node->kind = ANDROID_LINEAR;
    else if (!strcmp(name, "TextView")) node->kind = ANDROID_TEXT;
    else if (!strcmp(name, "Button")) node->kind = ANDROID_BUTTON;
    else if (!strcmp(name, "EditText")) node->kind = ANDROID_EDIT;
    else if (!strcmp(name, "CheckBox")) node->kind = ANDROID_CHECKBOX;
    else if (!strcmp(name, "RadioGroup")) { node->kind = ANDROID_RADIO_GROUP; node->vertical = 1; }
    else if (!strcmp(name, "RadioButton")) node->kind = ANDROID_RADIO;
    else if (!strcmp(name, "ToggleButton")) { node->kind = ANDROID_TOGGLE; strcpy(node->text_on, "ON"); strcpy(node->text_off, "OFF"); }
    else if (!strcmp(name, "FrameLayout")) node->kind = ANDROID_FRAME;
    else if (!strcmp(name, "Switch")) { node->kind = ANDROID_SWITCH; strcpy(node->text_on, "ON"); strcpy(node->text_off, "OFF"); }
    else if (!strcmp(name, "SeekBar")) { node->kind = ANDROID_SEEKBAR; node->maximum = 100; }
    else return false;
    node->parent = reader->depth ? (int)reader->stack[reader->depth - 1u] : -1;
    if (node->parent < 0 && reader->count != 0u) return false;
    node->rtl = node->parent >= 0 ? reader->nodes[node->parent].rtl :
        android_locale_is_rtl(reader->config->language);
    if (node->parent >= 0) {
        enum android_view_kind parent = reader->nodes[node->parent].kind;
        if (parent != ANDROID_LINEAR && parent != ANDROID_RADIO_GROUP && parent != ANDROID_FRAME) return false;
        if (parent == ANDROID_RADIO_GROUP && node->kind != ANDROID_RADIO) return false;
        if (node->kind == ANDROID_RADIO && parent != ANDROID_RADIO_GROUP) return false;
        if (parent == ANDROID_FRAME) {
            for (size_t i = 0; i < reader->count; ++i) if (reader->nodes[i].parent == node->parent) return false;
        }
    }
    for (size_t i = 0; i < count; ++i) if (attrs[i].name && !strcmp(attrs[i].name, "style")) {
        static const struct { const char *name; uint32_t id; } keys[] = {{"textColor",0x01010098u},{"textSize",0x01010095u},{"textStyle",0x01010097u},{"gravity",0x010100afu}};
        if (attrs[i].type != 1u) return false;
        for (size_t k = 0; k < sizeof(keys)/sizeof(keys[0]); ++k) {
            xx_apk_resource_value v; char text[1024];
            if (xx_apk_resolve_style_attribute_for_config(reader->apk, attrs[i].data, keys[k].id, reader->config, &v, text, sizeof(text)) &&
                !android_style_value(reader, node, keys[k].name, v.type, v.data)) return false;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const xx_apk_xml_attribute *a = &attrs[i];
        if (!a->name) return false;
        if (!strcmp(a->name, "id")) {
            if (a->type != 1u) return false;
            node->id = a->data;
        } else if (!strcmp(a->name, "text")) {
            if (!android_layout_text(reader, a, node->text, sizeof(node->text))) return false;
        } else if (!strcmp(a->name, "textOn")) {
            if ((node->kind != ANDROID_TOGGLE && node->kind != ANDROID_SWITCH) || !android_layout_text(reader, a, node->text_on, sizeof(node->text_on))) return false;
        } else if (!strcmp(a->name, "textOff")) {
            if ((node->kind != ANDROID_TOGGLE && node->kind != ANDROID_SWITCH) || !android_layout_text(reader, a, node->text_off, sizeof(node->text_off))) return false;
        } else if (!strcmp(a->name, "checkedButton")) {
            if (node->kind != ANDROID_RADIO_GROUP || a->type != 1u) return false;
            node->checked_id = a->data;
        } else if (!strcmp(a->name, "layoutDirection")) {
            if (a->type != 0x10u || a->data > 3u) return false;
            if (a->data < 2u) node->rtl = a->data;
            else if (a->data == 3u) node->rtl = android_locale_is_rtl(reader->config->language);
        } else if (!strcmp(a->name, "orientation")) {
            if ((node->kind != ANDROID_LINEAR && node->kind != ANDROID_RADIO_GROUP) || a->type != 0x10u || a->data > 1u) return false;
            node->vertical = (int)a->data;
        } else if (!strcmp(a->name, "clickable") || !strcmp(a->name, "focusable")) {
            if (a->type != 0x12u) return false;
            if (!strcmp(a->name, "clickable")) node->clickable = a->data != 0u; else node->focusable = a->data != 0u;
        } else if (!strcmp(a->name, "clipChildren")) {
            if (a->type != 0x12u || !a->data) return false;
        } else if (!strcmp(a->name, "singleLine")) {
            if (a->type != 0x12u) return false; node->single_line = a->data != 0u;
        } else if (!strcmp(a->name, "checked")) {
            if ((node->kind != ANDROID_CHECKBOX && node->kind != ANDROID_RADIO && node->kind != ANDROID_TOGGLE && node->kind != ANDROID_SWITCH) || a->type != 0x12u) return false;
            node->checked = a->data != 0u;
        } else if (!strcmp(a->name, "max") || !strcmp(a->name, "progress") || !strcmp(a->name, "min")) {
            if (node->kind != ANDROID_SEEKBAR || a->type != 0x10u || a->data > INT32_MAX) return false;
            if (!strcmp(a->name, "max")) node->maximum = (int)a->data;
            else if (!strcmp(a->name, "min")) node->minimum = (int)a->data;
            else node->progress = (int)a->data;
        } else if (!strcmp(a->name, "textColor") || !strcmp(a->name, "background") || !strcmp(a->name, "padding") ||
                   !strcmp(a->name, "paddingTop") || !strcmp(a->name, "paddingBottom") || !strcmp(a->name, "paddingLeft") || !strcmp(a->name, "paddingRight") || !strcmp(a->name, "textSize") ||
                   !strcmp(a->name, "textStyle") || !strcmp(a->name, "gravity") || !strncmp(a->name, "layout_margin", 13u)) {
            if (!android_style_value(reader, node, a->name, a->type, a->data)) return false;
        } else if (!strcmp(a->name, "layout_width") || !strcmp(a->name, "layout_height")) {
            unsigned *mode = !strcmp(a->name, "layout_width") ? &node->width_mode : &node->height_mode;
            unsigned *px = !strcmp(a->name, "layout_width") ? &node->width_px : &node->height_px;
            if (a->type == 0x10u && a->data == 0xffffffffu) *mode = 1u;
            else if (a->type == 0x10u && a->data == 0xfffffffeu) *mode = 0u;
            else { xx_apk_resource_value value = {a->type, a->data}; double pixels; char ignored[8];
                if (a->type == 1u && !xx_apk_resolve_resource_value_for_config(reader->apk,a->data,reader->config,&value,ignored,sizeof(ignored))) return false;
                if (!xx_apk_dimension_to_pixels(&value,reader->density,reader->density,&pixels) || pixels < 0 || pixels > 4096) return false;
                *mode = 2u; *px = (unsigned)(pixels + 0.5);
            }
            if (!strcmp(a->name, "layout_width")) node->match_width = *mode == 1u;
        } else if (!strcmp(a->name, "layout_weight")) {
            if (a->type != 4u) return false;
            memcpy(&node->weight, &a->data, sizeof(node->weight));
            if (!(node->weight >= 0.0f && node->weight <= 10000.0f)) return false;
        } else if (strcmp(a->name, "style") && strcmp(a->name, "singleLine")) return false;
    }
    reader->stack[reader->depth++] = reader->count++;
    return true;
}

static xxemul_status android_inflate_layout(guest_machine *guest, uint32_t layout_id)
{
    xx_io_device *device;
    xx_apk apk;
    struct android_layout_reader reader = {0};
    uint8_t *xml = NULL;
    size_t xml_size = 0, old_count;
    char path[512];
    xxemul_status status = XXEMUL_STATUS_INVALID_IMAGE;
    uint32_t references[16] = {0};
    static const char *const classes[] = {NULL, "Landroid/widget/TextView;", "Landroid/widget/Button;",
        "Landroid/widget/LinearLayout;", "Landroid/widget/EditText;", "Landroid/widget/CheckBox;",
        "Landroid/widget/RadioGroup;", "Landroid/widget/RadioButton;", "Landroid/widget/ToggleButton;", "Landroid/widget/FrameLayout;",
        "Landroid/widget/Switch;", "Landroid/widget/SeekBar;"};
    if (!guest || !layout_id || !xxemul_dex_is_apk(guest->program)) return XXEMUL_STATUS_INVALID_ARGUMENT;
    device = xx_io_file_open(guest->apk_path, "rb");
    if (!device) return XXEMUL_STATUS_IO_ERROR;
    xx_apk_init(&apk, device, 0);
    reader.apk = &apk;
    reader.config = &guest->resource_config;
    reader.density = guest->density;
    if (!xx_apk_handle_base_info(xx_apk_to_format(&apk), NULL)) goto done;
    (void)xx_apk_get_launcher_theme(&apk, &reader.theme_id);
    guest->theme_id = reader.theme_id;
    if (!xx_apk_resolve_resource_string_for_config(&apk, layout_id, &guest->resource_config, path, sizeof(path)) ||
        strncmp(path, "res/layout/", 11u) || !xx_zip_read_file(&apk.zip, path, 1024u * 1024u, &xml, &xml_size, NULL) ||
        !xx_apk_visit_binary_xml(xml, xml_size, android_layout_element, &reader) || reader.depth || !reader.count ||
        !android_reserve_views(guest, guest->view_count + reader.count)) goto done;
    old_count = guest->view_count;
    for (size_t i = 0; i < reader.count; ++i) {
        struct android_layout_node *node = &reader.nodes[i];
        struct android_view *view = &guest->views[guest->view_count];
        status = xxemul_dex_vm_new_object(guest->vm, classes[node->kind], &references[i]);
        if (status != XXEMUL_STATUS_OK) { guest->view_count = old_count; goto done; }
        memset(view, 0, sizeof(*view));
        view->reference = references[i]; view->kind = node->kind; view->id = node->id;
        view->vertical = node->vertical; view->checked = node->checked; view->checked_id = node->checked_id;
        view->minimum = node->minimum; view->maximum = node->maximum; view->progress = node->progress;
        view->foreground = node->foreground; view->background = node->background;
        view->foreground_id = node->foreground_id; view->background_id = node->background_id;
        view->has_foreground = node->has_foreground; view->has_background = node->has_background;
        view->text_size = node->text_size; view->text_style = node->text_style; view->gravity = node->gravity;
        view->padding = node->padding; view->match_width = node->match_width; view->clickable = node->clickable; view->focusable = node->focusable; view->single_line=node->single_line;
        view->padding_left = node->padding_left; view->padding_right = node->padding_right;
        view->padding_top = node->padding_top; view->padding_bottom = node->padding_bottom;
        view->rtl=node->rtl;
        view->margin_left=node->margin_left; view->margin_right=node->margin_right;
        if (node->has_margin_start) { if (node->rtl) view->margin_right=node->margin_start; else view->margin_left=node->margin_start; }
        if (node->has_margin_end) { if (node->rtl) view->margin_left=node->margin_end; else view->margin_right=node->margin_end; }
        view->margin_top=node->margin_top; view->margin_bottom=node->margin_bottom;
        view->width_mode = node->width_mode; view->height_mode = node->height_mode;
        view->width_px = node->width_px; view->height_px = node->height_px; view->weight = node->weight;
        if (view->has_foreground || view->has_background || view->text_size || view->text_style) guest->styled = 1;
        if (view->rtl || view->weight > 0.0f || view->margin_left || view->margin_right || view->margin_top || view->margin_bottom ||
            view->width_mode == 2u || view->height_mode == 2u || strchr(node->text, '\n') ||
            (view->padding && (i != 0u || view->padding != 8u)) ||
            (!view->padding && (view->padding_left || view->padding_right || view->padding_top || view->padding_bottom))) guest->enhanced_layout = 1;
        if (view->kind == ANDROID_SEEKBAR && (view->minimum > view->maximum || view->progress < view->minimum || view->progress > view->maximum)) {
            guest->view_count = old_count; status = XXEMUL_STATUS_INVALID_IMAGE; goto done;
        }
        memcpy(view->text, node->text, sizeof(view->text));
        memcpy(view->text_on, node->text_on, sizeof(view->text_on));
        memcpy(view->text_off, node->text_off, sizeof(view->text_off));
        ++guest->view_count;
        if (node->parent >= 0) {
            struct android_view *parent = &guest->views[old_count + (size_t)node->parent];
            view->parent = parent->reference;
            if (!android_view_child(parent, view->reference)) { guest->view_count = old_count; status = XXEMUL_STATUS_OUT_OF_MEMORY; goto done; }
        }
    }
    for (size_t i = old_count; i < guest->view_count; ++i) {
        struct android_view *group = &guest->views[i];
        int found = 0;
        if (group->kind != ANDROID_RADIO_GROUP) continue;
        if (!group->checked_id) {
            for (size_t j = 0; j < group->child_count; ++j) {
                size_t child = android_text_view_index(guest, group->children[j]);
                if (child != SIZE_MAX && guest->views[child].checked) group->checked_id = guest->views[child].id;
            }
        }
        for (size_t j = 0; j < group->child_count; ++j) {
            size_t child = android_text_view_index(guest, group->children[j]);
            if (child == SIZE_MAX) { guest->view_count = old_count; status = XXEMUL_STATUS_INVALID_IMAGE; goto done; }
            guest->views[child].checked = group->checked_id && guest->views[child].id == group->checked_id;
            if (guest->views[child].checked) found = 1;
        }
        if (group->checked_id && !found) { guest->view_count = old_count; status = XXEMUL_STATUS_INVALID_IMAGE; goto done; }
    }
    guest->content_view = references[0];
    status = XXEMUL_STATUS_OK;
done:
    xx_mem_free(xml);
    xx_apk_destroy(&apk);
    xx_io_close(device);
    return status;
}

const char *guest_format_names(void)
{
    return "apk or dex";
}

static int32_t signed_word(uint32_t value)
{
    int32_t number;
    memcpy(&number, &value, sizeof(number));
    return number;
}

static void write_bytes(guest_machine *guest, int stream, const void *bytes, size_t size)
{
    if (guest->output && size) guest->output(guest->output_context, stream, bytes, size);
}

static void write_character(guest_machine *guest, int stream, uint32_t value)
{
    unsigned char bytes[4];
    size_t size;
    if (value >= 0xd800 && value <= 0xdfff) value = 0xfffd;
    if (value < 0x80) {
        bytes[0] = (unsigned char)value;
        size = 1;
    } else if (value < 0x800) {
        bytes[0] = (unsigned char)(0xc0 | (value >> 6));
        bytes[1] = (unsigned char)(0x80 | (value & 0x3f));
        size = 2;
    } else if (value < 0x10000) {
        bytes[0] = (unsigned char)(0xe0 | (value >> 12));
        bytes[1] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | (value & 0x3f));
        size = 3;
    } else {
        bytes[0] = (unsigned char)(0xf0 | (value >> 18));
        bytes[1] = (unsigned char)(0x80 | ((value >> 12) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        bytes[3] = (unsigned char)(0x80 | (value & 0x3f));
        size = 4;
    }
    write_bytes(guest, stream, bytes, size);
}

static void write_string(guest_machine *guest, int stream, const char *text)
{
    const unsigned char *start = (const unsigned char *)text;
    const unsigned char *cursor = start;
    const unsigned char *end = start + strlen(text);
    /* Convert DEX MUTF-8 null and surrogate code units for UTF-8 output. */
    while (cursor < end) {
        uint32_t value;
        size_t length;
        if (end - cursor >= 2 && cursor[0] == 0xc0 && cursor[1] == 0x80) {
            value = 0;
            length = 2;
        } else if (end - cursor >= 3 && cursor[0] == 0xed && (cursor[1] & 0xe0) == 0xa0 && (cursor[2] & 0xc0) == 0x80) {
            value = 0xd000 | ((uint32_t)(cursor[1] & 0x3f) << 6) | (cursor[2] & 0x3f);
            length = 3;
            if (value < 0xdc00 && end - cursor >= 6 && cursor[3] == 0xed && (cursor[4] & 0xf0) == 0xb0 && (cursor[5] & 0xc0) == 0x80) {
                uint32_t low = ((uint32_t)(cursor[4] & 0x0f) << 6) | (cursor[5] & 0x3f);
                value = 0x10000 + ((value - 0xd800) << 10) + low;
                length = 6;
            }
        } else {
            ++cursor;
            continue;
        }
        write_bytes(guest, stream, start, (size_t)(cursor - start));
        write_character(guest, stream, value);
        cursor += length;
        start = cursor;
    }
    write_bytes(guest, stream, start, (size_t)(end - start));
}

static xxemul_status android_notify(guest_machine *guest, uint32_t listener, const char *name,
                                    const char *prototype, const uint32_t *args, size_t count);
static xxemul_status android_log(guest_machine *guest, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, xxemul_dex_value *result);
#include "android_app.inc"

static xxemul_status read_static_field(void *context, const char *owner, const char *name, const char *descriptor, uint64_t *value)
{
    guest_machine *guest = context;
    if (strcmp(owner, "Ljava/lang/System;") || strcmp(descriptor, PRINT_STREAM)) return app_static_field(guest, owner, name, value);
    if (!strcmp(name, "out")) *value = guest->stdout_ref;
    else if (!strcmp(name, "err")) *value = guest->stderr_ref;
    else return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    return XXEMUL_STATUS_OK;
}

static xxemul_status print_stream(guest_machine *guest, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count)
{
    char number[32];
    int stream;
    int newline = !strcmp(method->name, "println");
    if (!count) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (words[0] == guest->stdout_ref) stream = 1;
    else if (words[0] == guest->stderr_ref) stream = 2;
    else return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    if (count == 1 && !strcmp(method->name, "flush") && !strcmp(method->prototype, "()V")) return XXEMUL_STATUS_OK;
    if (!newline && strcmp(method->name, "print")) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    if (count == 2 && (!strcmp(method->prototype, "(Ljava/lang/String;)V") || !strcmp(method->prototype, "(Ljava/lang/Object;)V"))) {
        const char *value = words[1] ? xxemul_dex_vm_get_string(vm, words[1]) : "null";
        if (!value) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        write_string(guest, stream, value);
    } else if (count == 2 && !strcmp(method->prototype, "(I)V")) {
        snprintf(number, sizeof(number), "%" PRId32, signed_word(words[1]));
        write_string(guest, stream, number);
    } else if (count == 3 && !strcmp(method->prototype, "(J)V")) {
        uint64_t bits = words[1] | ((uint64_t)words[2] << 32);
        int64_t value;
        memcpy(&value, &bits, sizeof(value));
        snprintf(number, sizeof(number), "%" PRId64, value);
        write_string(guest, stream, number);
    } else if (count == 2 && !strcmp(method->prototype, "(Z)V")) {
        write_string(guest, stream, words[1] ? "true" : "false");
    } else if (count == 2 && !strcmp(method->prototype, "(C)V")) {
        write_character(guest, stream, words[1] & 0xffffu);
    } else if (count != 1 || !newline || strcmp(method->prototype, "()V")) {
        return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    }
    if (newline) write_bytes(guest, stream, "\n", 1);
    return XXEMUL_STATUS_OK;
}

static xxemul_status android_log(guest_machine *guest, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, xxemul_dex_value *result)
{
    const char *tag = words[0] ? xxemul_dex_vm_get_string(vm, words[0]) : "null";
    const char *message = words[1] ? xxemul_dex_vm_get_string(vm, words[1]) : "null";
    int stream = strchr("we", method->name[0]) ? 2 : 1;
    if (!tag || !message) return XXEMUL_STATUS_ADDRESS_FAULT;
    write_bytes(guest, stream, "[android log ", 13);
    write_string(guest, stream, method->name);
    write_bytes(guest, stream, "] ", 2);
    write_string(guest, stream, tag);
    write_bytes(guest, stream, ": ", 2);
    write_string(guest, stream, message);
    write_bytes(guest, stream, "\n", 1);
    result->kind = XXEMUL_DEX_VALUE_WORD;
    result->value = strlen(message);
    return XXEMUL_STATUS_OK;
}

static xxemul_status android_external(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                      xxemul_dex_value *result)
{
    guest_machine *guest = context;
    const char *selector = method->selector;
    int handled;
    xxemul_status app_status = app_external(guest, method, words, count, result, &handled);
    if (handled) return app_status;
    if ((!strcmp(selector, "Landroid/widget/TextView;-><init>(Landroid/content/Context;)V") ||
         !strcmp(selector, "Landroid/widget/Button;-><init>(Landroid/content/Context;)V") ||
         !strcmp(selector, "Landroid/widget/LinearLayout;-><init>(Landroid/content/Context;)V") ||
         !strcmp(selector, "Landroid/widget/ScrollView;-><init>(Landroid/content/Context;)V")) && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        if (!words[0] || !words[1]) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (index == SIZE_MAX) {
            index = android_view_new(guest, words[0]);
            if (index == SIZE_MAX) return XXEMUL_STATUS_LIMIT_REACHED;
        }
        guest->views[index].kind = !strcmp(method->class_descriptor, "Landroid/widget/LinearLayout;") ? ANDROID_LINEAR :
                                   !strcmp(method->class_descriptor, "Landroid/widget/ScrollView;") ? ANDROID_SCROLL :
                                   !strcmp(method->class_descriptor, "Landroid/widget/Button;") ? ANDROID_BUTTON : ANDROID_TEXT;
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/TextView;->setText(Ljava/lang/CharSequence;)V") ||
         !strcmp(selector, "Landroid/widget/Button;->setText(Ljava/lang/CharSequence;)V") ||
         !strcmp(selector, "Landroid/widget/EditText;->setText(Ljava/lang/CharSequence;)V") ||
         !strcmp(selector, "Landroid/widget/CheckBox;->setText(Ljava/lang/CharSequence;)V")) && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        const char *text = words[1] ? xxemul_dex_vm_get_string(vm, words[1]) : "";
        if (index == SIZE_MAX || !text || android_container(&guest->views[index])) return XXEMUL_STATUS_INVALID_ARGUMENT;
        android_view_text(&guest->views[index], text);
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Landroid/widget/EditText;->getText()Landroid/text/Editable;") && count == 1) {
        size_t index = android_text_view_index(guest, words[0]);
        xxemul_status status;
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_EDIT) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (!guest->views[index].editable) {
            status = xxemul_dex_vm_new_object(vm, "Landroid/text/Editable;", &guest->views[index].editable);
            if (status != XXEMUL_STATUS_OK) return status;
        }
        result->kind = XXEMUL_DEX_VALUE_OBJECT; result->value = guest->views[index].editable;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Ljava/lang/Object;->toString()Ljava/lang/String;") ||
         !strcmp(selector, "Landroid/text/Editable;->toString()Ljava/lang/String;")) && count == 1) {
        size_t index = android_editable_index(guest, words[0]);
        uint32_t reference;
        xxemul_status status;
        if (index == SIZE_MAX) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        status = xxemul_dex_vm_new_string(vm, guest->views[index].text, &reference);
        if (status != XXEMUL_STATUS_OK) return status;
        result->kind = XXEMUL_DEX_VALUE_OBJECT; result->value = reference;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/CheckBox;->isChecked()Z") ||
         !strcmp(selector, "Landroid/widget/RadioButton;->isChecked()Z") ||
         !strcmp(selector, "Landroid/widget/ToggleButton;->isChecked()Z") ||
         !strcmp(selector, "Landroid/widget/Switch;->isChecked()Z") ||
         !strcmp(selector, "Landroid/widget/CompoundButton;->isChecked()Z")) && count == 1) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || (guest->views[index].kind != ANDROID_CHECKBOX && guest->views[index].kind != ANDROID_RADIO &&
                                  guest->views[index].kind != ANDROID_TOGGLE && guest->views[index].kind != ANDROID_SWITCH)) return XXEMUL_STATUS_INVALID_ARGUMENT;
        result->kind = XXEMUL_DEX_VALUE_WORD; result->value = (uint32_t)guest->views[index].checked;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Landroid/widget/SeekBar;->getProgress()I") && count == 1) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_SEEKBAR) return XXEMUL_STATUS_INVALID_ARGUMENT;
        result->kind = XXEMUL_DEX_VALUE_WORD; result->value = (uint32_t)guest->views[index].progress;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/Switch;->setOnCheckedChangeListener(Landroid/widget/CompoundButton$OnCheckedChangeListener;)V") ||
         !strcmp(selector, "Landroid/widget/CompoundButton;->setOnCheckedChangeListener(Landroid/widget/CompoundButton$OnCheckedChangeListener;)V") ||
         !strcmp(selector, "Landroid/widget/SeekBar;->setOnSeekBarChangeListener(Landroid/widget/SeekBar$OnSeekBarChangeListener;)V")) && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || (guest->views[index].kind != ANDROID_SWITCH && guest->views[index].kind != ANDROID_SEEKBAR))
            return XXEMUL_STATUS_INVALID_ARGUMENT;
        guest->views[index].listener = words[1]; result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Landroid/widget/RadioGroup;->getCheckedRadioButtonId()I") && count == 1) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_RADIO_GROUP) return XXEMUL_STATUS_INVALID_ARGUMENT;
        result->kind = XXEMUL_DEX_VALUE_WORD; result->value = guest->views[index].checked_id ? guest->views[index].checked_id : UINT32_MAX;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Landroid/widget/LinearLayout;->setOrientation(I)V") && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_LINEAR || words[1] > 1u) return XXEMUL_STATUS_INVALID_ARGUMENT;
        guest->views[index].vertical = (int)words[1];
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/LinearLayout;->removeAllViews()V") ||
         !strcmp(selector, "Landroid/view/ViewGroup;->removeAllViews()V")) && count == 1) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || !android_container(&guest->views[index])) return XXEMUL_STATUS_INVALID_ARGUMENT;
        for (size_t i = 0; i < guest->views[index].child_count; ++i) {
            size_t child = android_text_view_index(guest, guest->views[index].children[i]);
            if (child != SIZE_MAX) guest->views[child].parent = 0;
        }
        guest->views[index].child_count = 0;
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/LinearLayout;->addView(Landroid/view/View;)V") ||
         !strcmp(selector, "Landroid/widget/ScrollView;->addView(Landroid/view/View;)V") ||
         !strcmp(selector, "Landroid/view/ViewGroup;->addView(Landroid/view/View;)V")) && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        size_t child = android_text_view_index(guest, words[1]);
        if (index == SIZE_MAX || child == SIZE_MAX || index == child || (guest->views[index].kind != ANDROID_LINEAR &&
            (guest->views[index].kind != ANDROID_SCROLL || guest->views[index].child_count)) ||
            guest->views[child].parent) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        for (size_t cursor = index; cursor != SIZE_MAX; cursor = android_text_view_index(guest, guest->views[cursor].parent))
            if (cursor == child) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (!android_view_attach(guest, words[0], words[1])) return XXEMUL_STATUS_OUT_OF_MEMORY;
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Landroid/widget/Button;->setOnClickListener(Landroid/view/View$OnClickListener;)V") ||
         !strcmp(selector, "Landroid/view/View;->setOnClickListener(Landroid/view/View$OnClickListener;)V")) && count == 2) {
        size_t index = android_text_view_index(guest, words[0]);
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_BUTTON) return XXEMUL_STATUS_INVALID_ARGUMENT;
        guest->views[index].listener = words[1];
        result->kind = XXEMUL_DEX_VALUE_VOID;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(method->class_descriptor, PRINT_STREAM)) return print_stream(guest, vm, method, words, count);
    if (!strcmp(method->class_descriptor, "Landroid/util/Log;") && strlen(method->name) == 1 && strchr("vdiwe", method->name[0]) &&
        !strcmp(method->prototype, "(Ljava/lang/String;Ljava/lang/String;)I") && count == 2)
        return android_log(guest, vm, method, words, result);
    if (!strcmp(selector, "Ljava/lang/System;->exit(I)V") && count == 1) {
        guest->exit_code = signed_word(words[0]);
        guest->state = GUEST_EXITED;
        return XXEMUL_STATUS_HALTED;
    }
    if ((count == 1 && (!strcmp(selector, "Ljava/lang/Object;-><init>()V") || !strcmp(selector, ACTIVITY "-><init>()V") ||
                        !strcmp(selector, ACTIVITY "->onStart()V") || !strcmp(selector, ACTIVITY "->onResume()V"))) ||
        (count == 2 && !strcmp(selector, ACTIVITY "->onCreate" BUNDLE_ARGUMENT)))
        return XXEMUL_STATUS_OK;
    return xapkemul_android_host_invoke(guest->host, vm, method, words, count, result);
}

static xxemul_status android_intercept(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                       xxemul_dex_value *result, bool *handled)
{
    guest_machine *guest = context;
    if (!method->code_units && count == 2 &&
        ((!strcmp(method->name, "setContentView") && !strcmp(method->prototype, "(I)V")) ||
         (!strcmp(method->name, "findViewById") && !strcmp(method->prototype, "(I)Landroid/view/View;")))) {
        int activity = 0;
        xxemul_status status = xxemul_dex_vm_is_instance(vm, words[0], ACTIVITY, &activity);
        if (status != XXEMUL_STATUS_OK) return status;
        if (activity) {
            *handled = true;
            if (!strcmp(method->name, "setContentView")) {
                result->kind = XXEMUL_DEX_VALUE_VOID;
                return android_inflate_layout(guest, words[1]);
            }
            result->kind = XXEMUL_DEX_VALUE_OBJECT; result->value = 0;
            size_t root = android_text_view_index(guest, guest->content_view);
            if (root != SIZE_MAX) result->value = android_find_view_id(guest, root, words[1], 0u);
            return XXEMUL_STATUS_OK;
        }
    }
    if (!method->code_units && !strcmp(method->name, "setContentView") &&
        !strcmp(method->prototype, "(Landroid/view/View;)V") && count == 2) {
        int activity = 0;
        xxemul_status status = xxemul_dex_vm_is_instance(vm, words[0], ACTIVITY, &activity);
        if (status != XXEMUL_STATUS_OK) return status;
        if (activity) {
            size_t index = android_text_view_index(guest, words[1]);
            if (index == SIZE_MAX || guest->views[index].parent)
                return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
            guest->content_view = words[1];
            result->kind = XXEMUL_DEX_VALUE_VOID;
            *handled = true;
            return XXEMUL_STATUS_OK;
        }
    }
    /* Let actual superclass lifecycle implementations run when present. */
    if (method->code_units && !strcmp(method->name, "onCreate")) {
        *handled = false;
        return XXEMUL_STATUS_OK;
    }
    return xapkemul_android_host_intercept(guest->host, vm, method, words, count, result, handled);
}

static int android_relationship(void *context, const char *source, const char *destination)
{
    if (!strcmp(source, "Ljava/lang/String;") && (!strcmp(destination, "Ljava/lang/CharSequence;") || !strcmp(destination, "Ljava/lang/Comparable;") ||
                                                    !strcmp(destination, "Ljava/io/Serializable;")))
        return 1;
    if ((!strcmp(source, "Landroid/widget/TextView;") || !strcmp(source, "Landroid/widget/Button;") ||
         !strcmp(source, "Landroid/widget/EditText;") || !strcmp(source, "Landroid/widget/CheckBox;") ||
         !strcmp(source, "Landroid/widget/RadioButton;") || !strcmp(source, "Landroid/widget/ToggleButton;") ||
         !strcmp(source, "Landroid/widget/LinearLayout;") || !strcmp(source, "Landroid/widget/RadioGroup;") ||
         !strcmp(source, "Landroid/widget/FrameLayout;") || !strcmp(source, "Landroid/widget/Switch;") ||
         !strcmp(source, "Landroid/widget/SeekBar;")) && !strcmp(destination, "Landroid/view/View;")) return 1;
    if ((!strcmp(source, "Landroid/widget/Button;") || !strcmp(source, "Landroid/widget/EditText;") ||
         !strcmp(source, "Landroid/widget/CheckBox;") || !strcmp(source, "Landroid/widget/RadioButton;") ||
         !strcmp(source, "Landroid/widget/ToggleButton;") || !strcmp(source, "Landroid/widget/Switch;")) && !strcmp(destination, "Landroid/widget/TextView;")) return 1;
    if ((!strcmp(source, "Landroid/widget/CheckBox;") || !strcmp(source, "Landroid/widget/RadioButton;") ||
         !strcmp(source, "Landroid/widget/ToggleButton;") || !strcmp(source, "Landroid/widget/Switch;")) && (!strcmp(destination, "Landroid/widget/Button;") ||
                                                        !strcmp(destination, "Landroid/widget/CompoundButton;"))) return 1;
    if (!strcmp(source, "Landroid/widget/RadioGroup;") && !strcmp(destination, "Landroid/widget/LinearLayout;")) return 1;
    int related = xapkemul_android_host_relationship(context, source, destination);
    return related >= 0 ? related : app_relationship(source, destination);
}

static int configure_static(guest_machine *guest, size_t index)
{
    const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, index);
    enum launch_arguments arguments;
    if (!method || !method->code_units || !(method->access_flags & DEX_ACC_STATIC)) return 0;
    if (!strcmp(method->prototype, "(" STRING_ARGUMENT ")V") || !strcmp(method->prototype, "(" STRING_ARGUMENT ")I")) arguments = JAVA_ARGUMENTS;
    else if (!strcmp(method->prototype, "()V") || !strcmp(method->prototype, "()I")) arguments = NO_ARGUMENTS;
    else return 0;
    guest->launches[0] = (struct launch_method){index, arguments};
    guest->launch_count = 1;
    return 1;
}

static size_t instance_method(const xxemul_dex_program *program, const char *descriptor, const char *name, const char *prototype)
{
    for (size_t i = 0; i < xxemul_dex_method_count(program); ++i) {
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(program, i);
        if (method->code_units && !(method->access_flags & DEX_ACC_STATIC) && !strcmp(method->class_descriptor, descriptor) &&
            !strcmp(method->name, name) && !strcmp(method->prototype, prototype)) return i;
    }
    return SIZE_MAX;
}

static int configure_activity(guest_machine *guest, const char *descriptor, size_t on_create)
{
    size_t constructor = instance_method(guest->program, descriptor, "<init>", "()V");
    if (constructor == SIZE_MAX) return 0;
    guest->launches[guest->launch_count++] = (struct launch_method){constructor, ACTIVITY_RECEIVER};
    if (on_create != SIZE_MAX) guest->launches[guest->launch_count++] = (struct launch_method){on_create, ACTIVITY_BUNDLE};
    return 1;
}

static void add_lifecycle_method(guest_machine *guest, const char *descriptor, const char *name, const char *prototype, enum launch_arguments arguments)
{
    size_t index = xxemul_dex_vm_find_virtual_method(guest->vm, descriptor, name, prototype);
    if (index != SIZE_MAX) guest->launches[guest->launch_count++] = (struct launch_method){index, arguments};
}

static int select_launch(guest_machine *guest, const char *entry, char *error, size_t error_size)
{
    if (entry) {
        size_t index = xxemul_dex_find_method(guest->program, entry);
        if (index == SIZE_MAX) {
            snprintf(error, error_size, "DEX entry method was not found. %s", entry);
            return 0;
        }
        if (configure_static(guest, index)) return 1;
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, index);
        if (method->code_units && !(method->access_flags & DEX_ACC_STATIC) && !strcmp(method->name, "onCreate") && !strcmp(method->prototype, BUNDLE_ARGUMENT) &&
            configure_activity(guest, method->class_descriptor, index)) return 1;
        snprintf(error, error_size, "Entry must be a static ()V, ()I, (String[])V, or (String[])I method or an Activity onCreate(Bundle)");
        return 0;
    }

    const char *launcher = xxemul_dex_launcher_activity(guest->program);
    if (launcher && *launcher) {
        size_t length = strlen(launcher);
        char *descriptor = malloc(length + 3);
        if (!descriptor) {
            snprintf(error, error_size, "Cannot allocate launcher class descriptor");
            return 0;
        }
        descriptor[0] = 'L';
        for (size_t i = 0; i < length; ++i) descriptor[i + 1] = launcher[i] == '.' ? '/' : launcher[i];
        descriptor[length + 1] = ';';
        descriptor[length + 2] = '\0';
        int found = configure_activity(guest, descriptor, SIZE_MAX);
        free(descriptor);
        if (!found) snprintf(error, error_size, "APK launcher %s has no executable constructor taking zero arguments. Use --entry to select another method", launcher);
        return found;
    }

    /* A conventional main(String[]) takes priority over nonstandard zero-argument mains. */
    size_t index = SIZE_MAX;
    int priority = 0;
    int ambiguous = 0;
    for (size_t i = 0; i < xxemul_dex_method_count(guest->program); ++i) {
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, i);
        if (strcmp(method->name, "main") || !configure_static(guest, i)) continue;
        int candidate = guest->launches[0].arguments == JAVA_ARGUMENTS ? 2 : 1;
        if (candidate == priority) ambiguous = 1;
        else if (candidate > priority) {
            priority = candidate;
            index = i;
            ambiguous = 0;
        }
    }
    if (index != SIZE_MAX && !ambiguous) return configure_static(guest, index);
    snprintf(error, error_size, "%s. Use --entry with a full DEX method selector", ambiguous ? "Multiple Java main methods found" : "No APK launcher or Java main method found");
    return 0;
}

guest_machine *guest_open(const guest_options *options, guest_output output, void *context, char *error, size_t error_size)
{
    if (!error) error_size = 0;
    else if (error_size) error[0] = '\0';
    if (!options || !options->path || !*options->path) {
        snprintf(error, error_size, "Choose an APK or DEX to run");
        return NULL;
    }
    guest_machine *guest = calloc(1, sizeof(*guest));
    if (!guest) {
        snprintf(error, error_size, "Out of memory");
        return NULL;
    }
    guest->apk_path = malloc(strlen(options->path) + 1u);
    guest->app = calloc(1, sizeof(*guest->app));
    if (!guest->apk_path || !guest->app) { free(guest->apk_path); free(guest->app); free(guest); snprintf(error, error_size, "Out of memory"); return NULL; }
    strcpy(guest->apk_path, options->path);
    {   /* The document picker starts where the user works. */
        char *directory = options->workdir ? app_copy(options->workdir) : xx_fs_path_dir(options->path);
        guest->app->directory = app_copy(directory && *directory ? directory : ".");
        if (options->workdir) free(directory);
        else xx_str_free(directory);
        guest->app->audio_clock_ms = app_now_ms();
        if (!guest->app->directory) { snprintf(error, error_size, "Out of memory"); goto failed; }
    }
    guest->density = options->resource_density == 0.0f ? 1.0 : options->resource_density;
    if (!(guest->density >= 0.25 && guest->density <= 4.0)) { snprintf(error, error_size, "Invalid density (expected 0.25 to 4.0)"); goto failed; }
    if (options->resource_density != 0.0f && !xx_apk_density_to_dpi(guest->density, &guest->resource_config.density)) { snprintf(error, error_size, "Invalid resource density"); goto failed; }
    if (options->resource_locale && *options->resource_locale) {
        const char *locale = options->resource_locale;
        size_t length = strlen(locale);
        if ((length != 2u && length != 5u) || (length == 5u && locale[2] != '-') ||
            !((locale[0] >= 'a' && locale[0] <= 'z') || (locale[0] >= 'A' && locale[0] <= 'Z')) ||
            !((locale[1] >= 'a' && locale[1] <= 'z') || (locale[1] >= 'A' && locale[1] <= 'Z')) ||
            (length == 5u && (!((locale[3] >= 'a' && locale[3] <= 'z') || (locale[3] >= 'A' && locale[3] <= 'Z')) ||
                              !((locale[4] >= 'a' && locale[4] <= 'z') || (locale[4] >= 'A' && locale[4] <= 'Z'))))) {
            snprintf(error, error_size, "Invalid locale; use a two-letter language such as de or de-DE");
            goto failed;
        }
        guest->resource_config.language[0] = locale[0]; guest->resource_config.language[1] = locale[1];
        if (length == 5u) { guest->resource_config.region[0] = locale[3]; guest->resource_config.region[1] = locale[4]; }
    }
    guest->output = output;
    guest->output_context = context;
    guest->interactive = options->enable_display != 0;
    guest->smoke_test = options->smoke_test != 0;
    xxemul_status status;
    guest->program = xxemul_dex_create_file(options->path, &status);
    if (!guest->program) {
        snprintf(error, error_size, "Cannot load '%s' as APK or DEX. %s", options->path, xxemul_status_string(status));
        goto failed;
    }
    int is_apk = xxemul_dex_is_apk(guest->program);
    const char *format = is_apk ? "apk" : "dex";
    if (options->format && strcmp(options->format, format)) {
        snprintf(error, error_size, "Guest image is %s. --format must match the image", format);
        goto failed;
    }
    if (!select_launch(guest, options->entry, error, error_size)) goto failed;

    const struct launch_method *first = &guest->launches[0];
    const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, first->index);
    guest->host = xapkemul_android_host_create(options->workdir, method->class_descriptor, &status);
    if (!guest->host) {
        snprintf(error, error_size, "Cannot initialize Android host%s%s. %s", options->workdir ? " for " : "", options->workdir ? options->workdir : "",
                 xxemul_status_string(status));
        goto failed;
    }
    if (is_apk) {
        status = xapkemul_android_host_configure_native(guest->host, options->path, options->native_abi, NATIVE_INSTRUCTION_LIMIT, 0);
        if (status != XXEMUL_STATUS_OK) {
            snprintf(error, error_size, "Cannot initialize APK native library inventory. %s", xxemul_status_string(status));
            goto failed;
        }
        xapkemul_android_host_set_native_yield(guest->host, app_native_yield, guest);
        if (options->native_trace)
            xapkemul_android_host_set_native_trace(guest->host, options->native_trace, options->native_trace_context);
    }
    xapkemul_android_host_set_output(guest->host, output, context);

    xxemul_dex_vm_config config = {0};
    config.max_heap_bytes = (size_t)512u * 1024u * 1024u; /* array elements take eight bytes each */
    config.external_callback = android_external;
    config.external_context = guest;
    config.intercept_callback = android_intercept;
    config.intercept_context = guest;
    config.assignability_callback = android_relationship;
    config.assignability_context = guest->host;
    config.static_field_callback = read_static_field;
    config.static_field_context = guest;
    guest->vm = xxemul_dex_vm_create(guest->program, &config, &status);
    if (guest->vm && (status = xxemul_dex_vm_new_object(guest->vm, PRINT_STREAM, &guest->stdout_ref)) == XXEMUL_STATUS_OK)
        status = xxemul_dex_vm_new_object(guest->vm, PRINT_STREAM, &guest->stderr_ref);
    if (status == XXEMUL_STATUS_OK && first->arguments == JAVA_ARGUMENTS) {
        size_t count = options->argc > 1 ? (size_t)(options->argc - 1) : 0;
        const char *const *values = count && options->argv ? options->argv + 1 : NULL;
        status = xxemul_dex_vm_new_string_array(guest->vm, values, count, &guest->argv);
    }
    if (status == XXEMUL_STATUS_OK && first->arguments == ACTIVITY_RECEIVER) {
        status = xxemul_dex_vm_new_object(guest->vm, method->class_descriptor, &guest->activity);
        if (status == XXEMUL_STATUS_OK) {
            int activity;
            status = xxemul_dex_vm_is_instance(guest->vm, guest->activity, ACTIVITY, &activity);
            if (status != XXEMUL_STATUS_OK || !activity) {
                snprintf(error, error_size, "Cannot resolve %s as an Android Activity", method->class_descriptor);
                goto failed;
            }
            if (guest->launch_count == 1) add_lifecycle_method(guest, method->class_descriptor, "onCreate", BUNDLE_ARGUMENT, ACTIVITY_BUNDLE);
            add_lifecycle_method(guest, method->class_descriptor, "onStart", "()V", ACTIVITY_RECEIVER);
            add_lifecycle_method(guest, method->class_descriptor, "onResume", "()V", ACTIVITY_RECEIVER);
        }
    }
    if (!guest->vm || status != XXEMUL_STATUS_OK) {
        snprintf(error, error_size, "Cannot initialize DEX runtime. %s", xxemul_status_string(status));
        goto failed;
    }
    return guest;

failed:
    guest_close(guest);
    return NULL;
}

void guest_close(guest_machine *guest)
{
    if (!guest) return;
    app_destroy(guest);
    for (size_t i = 0; i < guest->view_count; ++i) android_view_free(&guest->views[i]);
    free(guest->views);
    xxemul_dex_vm_destroy(guest->vm);
    xapkemul_android_host_destroy(guest->host);
    xxemul_dex_destroy(guest->program);
    free(guest->apk_path);
    free(guest);
}

guest_result guest_run(guest_machine *guest, size_t instructions, uint64_t *executed)
{
    if (executed) *executed = 0;
    if (!guest) return GUEST_FAILED;
    if (guest->state != GUEST_RUNNING && guest->state != GUEST_WAITING) return guest->state;
    if (!instructions) return guest->state;
    if (guest->next_launch == guest->launch_count) {
        uint64_t ran = 0;
        int busy = app_run(guest, &ran);
        if (executed) *executed = ran;
        if (guest->state == GUEST_RUNNING && app_idle(guest)) guest->state = GUEST_EXITED;
        else if (guest->state == GUEST_RUNNING && !busy) xx_thread_sleep(1);
        /* Input is accepted while the background thread works. */
        return guest->state == GUEST_WAITING && busy ? GUEST_RUNNING : guest->state;
    }
    guest->app->ui_slices = 0;

    const struct launch_method *launch = &guest->launches[guest->next_launch];
    uint32_t words[2] = {0};
    size_t count = 0;
    switch (launch->arguments) {
    case NO_ARGUMENTS: break;
    case JAVA_ARGUMENTS: words[0] = guest->argv; count = 1; break;
    case ACTIVITY_RECEIVER: words[0] = guest->activity; count = 1; break;
    case ACTIVITY_BUNDLE: words[0] = guest->activity; count = 2; break;
    }
    xxemul_dex_result result;
    xxemul_status status = xxemul_dex_vm_invoke_with_limit(guest->vm, launch->index, words, count, instructions, &result);
    if (executed) *executed = result.instructions;
    if (status == XXEMUL_STATUS_HALTED && guest->state == GUEST_EXITED) return GUEST_EXITED;
    if (status != XXEMUL_STATUS_OK) {
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, result.method_index);
        snprintf(guest->error, sizeof(guest->error), "%s at %s +0x%" PRIx32 ". %s", xxemul_status_string(status),
                 method ? method->selector : "DEX entry", result.pc, result.diagnostic);
        guest->state = GUEST_FAILED;
    } else if (++guest->next_launch == guest->launch_count) {
        guest->exit_code = result.value_kind == XXEMUL_DEX_VALUE_WORD ? signed_word((uint32_t)result.value) : 0;
        guest->state = guest->interactive && !guest->smoke_test && guest->content_view ? GUEST_WAITING : app_idle(guest) ? GUEST_EXITED : GUEST_RUNNING;
    }
    return guest->state;
}

int guest_exit_code(const guest_machine *guest)
{
    return guest ? guest->exit_code : 0;
}

const char *guest_error(const guest_machine *guest)
{
    return guest ? guest->error : "Android guest is unavailable";
}

int guest_key(guest_machine *guest, uint8_t ascii, uint8_t scan_code)
{
    (void)guest;
    (void)ascii;
    (void)scan_code;
    return 1;
}

struct android_measure { size_t width, height; };

static struct android_measure android_draw_view(guest_machine *guest, size_t index, size_t left, size_t top, unsigned depth)
{
    struct android_view *view = &guest->views[index];
    struct android_measure measured = {0, 0};
    size_t x = left, y = top, max_x = left;
    const unsigned char *p;
    if (depth >= 16u || left >= 79u || top >= 25u) return measured;
    if (android_container(view)) {
        int vertical = view->kind == ANDROID_FRAME || view->kind == ANDROID_SCROLL || view->vertical;
        /* Text rows cannot start above the view: a scrolled list skips rows. */
        size_t outer = view->kind == ANDROID_LINEAR ? android_text_view_index(guest, view->parent) : SIZE_MAX;
        size_t skip = outer != SIZE_MAX && guest->views[outer].kind == ANDROID_SCROLL ? (size_t)guest->views[outer].scroll_y / 38u : 0u;
        if (view->kind == ANDROID_SCROLL) {
            size_t only = view->child_count ? android_text_view_index(guest, view->children[0]) : SIZE_MAX;
            size_t rows = only != SIZE_MAX ? guest->views[only].child_count : 0u, visible = (26u - top) / 2u;
            view->scroll_range = rows > visible ? (int)(rows - visible) * 38 : 0;
            if (view->scroll_y > view->scroll_range) view->scroll_y = view->scroll_range;
        }
        for (size_t i = skip; i < view->child_count && x < 79u && y < 25u; ++i) {
            size_t child = android_text_view_index(guest, view->children[i]);
            if (child != SIZE_MAX) {
                struct android_measure m = android_draw_view(guest, child, x, y, depth + 1u);
                if (vertical) {
                    if (m.width > measured.width) measured.width = m.width;
                    measured.height += m.height;
                    if (i + 1u < view->child_count) ++measured.height;
                    y = top + measured.height;
                } else {
                    measured.width += m.width;
                    if (i + 1u < view->child_count) measured.width += 2u;
                    if (m.height > measured.height) measured.height = m.height;
                    x = left + measured.width;
                }
            }
        }
        view->x = (unsigned)left * 8u; view->y = 2u + (unsigned)top * 19u;
        view->width = (unsigned)(view->match_width ? 80u - left : measured.width) * 8u;
        view->height = (unsigned)measured.height * 19u;
        return measured;
    }
    if (view->kind == ANDROID_SEEKBAR) {
        size_t width = 24u, knob;
        if (width > 79u - left) width = 79u - left;
        if (width < 3u) return measured;
        knob = view->maximum > view->minimum ? (size_t)(((int64_t)(view->progress - view->minimum) * (int64_t)(width - 3u)) /
                                                         (view->maximum - view->minimum)) : 0u;
        for (size_t i = 0; i < width; ++i)
            guest->view_cells[(top * 80u + left + i) * 2u] = i == 0 ? '[' : i + 1u == width ? ']' : i == knob + 1u ? 'o' : '-';
        view->x = (unsigned)left * 8u; view->y = 2u + (unsigned)top * 19u;
        view->width = (unsigned)width * 8u; view->height = 19u;
        /* Knob centers span the interior cells, excluding the brackets. */
        view->track_start = (unsigned)(left + 1u) * 8u + 4u;
        view->track_end = (unsigned)(left + width - 2u) * 8u + 4u;
        measured.width = width; measured.height = 1u; return measured;
    }
    if (view->kind == ANDROID_TEXT && view->match_width && (view->gravity & 7u) == 1u) {
        size_t text_width = strlen(view->text), available = 79u - left;
        if (text_width < available) x += (available - text_width) / 2u;
    }
    if ((view->kind == ANDROID_BUTTON || view->kind == ANDROID_EDIT || view->kind == ANDROID_TOGGLE || view->kind == ANDROID_SWITCH) && x + 1u < 79u) {
        guest->view_cells[(y * 80u + x++) * 2u] = '[';
        guest->view_cells[(y * 80u + x++) * 2u] = ' ';
    } else if ((view->kind == ANDROID_CHECKBOX || view->kind == ANDROID_RADIO) && x + 3u < 79u) {
        guest->view_cells[(y * 80u + x++) * 2u] = view->kind == ANDROID_RADIO ? '(' : '[';
        guest->view_cells[(y * 80u + x++) * 2u] = view->checked ? 'x' : ' ';
        guest->view_cells[(y * 80u + x++) * 2u] = view->kind == ANDROID_RADIO ? ')' : ']';
        guest->view_cells[(y * 80u + x++) * 2u] = ' ';
    }
    p = (const unsigned char *)((view->kind == ANDROID_TOGGLE || view->kind == ANDROID_SWITCH) ?
                                (view->checked ? view->text_on : view->text_off) : view->text);
    while (*p && y < 25u) {
        unsigned char c = *p++;
        if (c == '\n') { if (x > max_x) max_x = x; x = left; ++y; continue; }
        if (c == '\r') { if (x > max_x) max_x = x; x = left; continue; }
        if (c < 32u || c >= 127u) c = '?';
        guest->view_cells[(y * 80u + x) * 2u] = c;
        if (++x >= 79u) { if (x > max_x) max_x = x; x = left; ++y; }
    }
    if ((view->kind == ANDROID_BUTTON || view->kind == ANDROID_EDIT || view->kind == ANDROID_TOGGLE || view->kind == ANDROID_SWITCH) && y < 25u && x + 1u < 80u) {
        guest->view_cells[(y * 80u + x++) * 2u] = ' ';
        guest->view_cells[(y * 80u + x++) * 2u] = ']';
    }
    if (x > max_x) max_x = x;
    measured.width = max_x - left;
    measured.height = y < 25u ? y - top + 1u : 25u - top;
    if (measured.height) {
        /* 80x25 TEXT_VGA frames render 8x19 cells centered in 640x480. */
        view->x = (unsigned)left * 8u; view->y = 2u + (unsigned)top * 19u;
        view->width = (unsigned)(view->match_width && view->kind == ANDROID_TEXT ? 80u - left : measured.width) * 8u;
        view->height = (unsigned)measured.height * 19u;
    }
    return measured;
}

/* Styled layouts use the text display's 8x19 cells as a bounded approximation.
 * Padding is rounded up to whole cells, and positive weights divide remaining cells. */
static size_t android_cells(unsigned px, unsigned unit) { return (px + unit - 1u) / unit; }
/* Return the same bounded line to the measuring and painting passes.  Prefer
 * whitespace boundaries, but split a word that is wider than the view. */
static size_t android_text_line(const char **cursor, size_t width, int single_line,
                                char *line, int *more)
{
    const char *p = *cursor, *break_after = NULL;
    size_t n = 0, break_length = 0;
    *more = 0;
    if (!width) return 0;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r') { ++p; continue; }
        if (c == '\n' && !single_line) { ++p; *more = 1; break; }
        if (n == width) {
            if (single_line) break;
            if (c == ' ' || c == '\t') {
                while (*p == ' ' || *p == '\t') ++p;
            } else if (break_after && break_length) {
                p = break_after;
                n = break_length;
                while (*p == ' ' || *p == '\t') ++p;
            }
            *more = *p != '\0';
            break;
        }
        ++p;
        if (c == '\n' || c == '\t') c = ' ';
        if (c == ' ') { break_after = p; break_length = n; }
        line[n++] = (char)c;
    }
    *cursor = p;
    return n;
}
/* Margin cells are signed: negative margins overlap neighbouring geometry. */
static int android_margin_cells(int px, unsigned unit)
{
    return px < 0 ? -(int)android_cells((unsigned)-px,unit) : (int)android_cells((unsigned)px,unit);
}
static size_t android_margin_extent(size_t value, int a, int b, unsigned unit)
{
    int total = (int)value + android_margin_cells(a,unit) + android_margin_cells(b,unit);
    return total > 0 ? (size_t)total : 0u;
}
static size_t android_unmargin_extent(size_t value, int a, int b, unsigned unit)
{
    int total = (int)value - android_margin_cells(a,unit) - android_margin_cells(b,unit);
    return total > 0 ? (size_t)total : 0u;
}
static size_t android_natural(guest_machine *g, size_t index, int horizontal, unsigned depth)
{
    const struct android_view *v = &g->views[index]; size_t result = 0;
    if (depth >= 16u) return 0;
    if (android_container(v)) {
        int along = v->kind != ANDROID_FRAME && v->kind != ANDROID_SCROLL && (horizontal != !!v->vertical);
        for (size_t i = 0; i < v->child_count; ++i) {
            size_t child = android_text_view_index(g, v->children[i]), n;
            if (child == SIZE_MAX) continue;
            n = android_natural(g, child, horizontal, depth + 1u);
            n = horizontal ? android_margin_extent(n,g->views[child].margin_left,g->views[child].margin_right,8u) :
                             android_margin_extent(n,g->views[child].margin_top,g->views[child].margin_bottom,19u);
            if (along) result += n; else if (n > result) result = n;
        }
    } else if (horizontal) {
        const char *text = (v->kind == ANDROID_TOGGLE || v->kind == ANDROID_SWITCH) ? (v->checked ? v->text_on : v->text_off) : v->text;
        if (v->kind == ANDROID_SEEKBAR) result=24u;
        else { size_t line=0; for (const char *p=text; *p; ++p) { if (*p=='\n') { if(line>result) result=line; line=0; } else if (*p!='\r') ++line; } if(line>result) result=line; }
        if (v->kind == ANDROID_BUTTON || v->kind == ANDROID_EDIT || v->kind == ANDROID_TOGGLE || v->kind == ANDROID_SWITCH || v->kind == ANDROID_CHECKBOX || v->kind == ANDROID_RADIO) result += 4u;
    } else result = 1u;
    result += horizontal ? android_cells(v->padding_left, 8u) + android_cells(v->padding_right, 8u) :
                           android_cells(v->padding_top, 19u) + android_cells(v->padding_bottom, 19u);
    if ((horizontal ? v->width_mode : v->height_mode) == 2u)
        result = android_cells(horizontal ? v->width_px : v->height_px, horizontal ? 8u : 19u);
    return result;
}
static size_t android_natural_height(guest_machine *g, size_t index, size_t width, unsigned depth)
{
    const struct android_view *v=&g->views[index]; size_t top=android_cells(v->padding_top,19u), bottom=android_cells(v->padding_bottom,19u);
    size_t left=android_cells(v->padding_left,8u), right=android_cells(v->padding_right,8u), result=0;
    if(depth>=16u) return 0;
    if(v->height_mode==2u) return android_cells(v->height_px,19u);
    width=width>left+right ? width-left-right : 0u;
    if(v->kind==ANDROID_TEXT) {
        const char *p=v->text; char line[80]; int more;
        result=0;
        do { (void)android_text_line(&p,width>80u?80u:width,v->single_line,line,&more); ++result; } while(more);
    } else if(android_container(v)) {
        int vertical=v->kind==ANDROID_FRAME || v->kind==ANDROID_SCROLL || v->vertical;
        for(size_t i=0;i<v->child_count;++i) {
            size_t child=android_text_view_index(g,v->children[i]), h, available;
            if(child==SIZE_MAX) continue;
            available=android_unmargin_extent(width,g->views[child].margin_left,g->views[child].margin_right,8u);
            h=android_natural_height(g,child,available,depth+1u);
            h=android_margin_extent(h,g->views[child].margin_top,g->views[child].margin_bottom,19u);
            if(vertical) result+=h; else if(h>result) result=h;
        }
    } else result=1u;
    return top+result+bottom;
}
static void android_styled_layout(guest_machine *g, size_t index, size_t left, size_t top, size_t width, size_t height, unsigned depth)
{
    struct android_view *v = &g->views[index];
    size_t pl = android_cells(v->padding_left,8u), pr = android_cells(v->padding_right,8u);
    size_t pt = android_cells(v->padding_top,19u), pb = android_cells(v->padding_bottom,19u);
    size_t innerw, innerh;
    if (depth >= 16u || left >= 80u || top >= 25u || !width || !height) return;
    if (width > 80u-left) width=80u-left; if (height > 25u-top) height=25u-top;
    innerw = width > pl+pr ? width-pl-pr : 0u; innerh = height > pt+pb ? height-pt-pb : 0u;
    if (android_container(v)) {
        int vertical = v->kind == ANDROID_FRAME || v->kind == ANDROID_SCROLL || v->vertical;
        int main_size = (int)(vertical ? innerh : innerw), used = 0, cursor = 0;
        int *bases = calloc(v->child_count + 1u, sizeof(*bases)); float total_weight = 0.0f, remaining_weight;
        if (!bases) return;
        for (size_t i=0; i<v->child_count; ++i) {
            size_t child=android_text_view_index(g,v->children[i]); size_t available, base;
            struct android_view *c;
            if(child==SIZE_MAX) continue; c=&g->views[child];
            available=android_unmargin_extent(innerw,c->margin_left,c->margin_right,8u);
            if(c->width_mode==2u) { size_t fixed=android_cells(c->width_px,8u); if(fixed<available) available=fixed; }
            else if(c->width_mode==0u) { size_t natural=android_natural(g,child,1,depth+1u); if(natural<available) available=natural; }
            base=vertical ? android_natural_height(g,child,available,depth+1u) : android_natural(g,child,1,depth+1u);
            bases[i]=(int)base + (vertical ? android_margin_cells(c->margin_top,19u)+android_margin_cells(c->margin_bottom,19u) : android_margin_cells(c->margin_left,8u)+android_margin_cells(c->margin_right,8u));
            used+=bases[i]; total_weight+=c->weight;
        }
        remaining_weight=total_weight;
        int remaining = used < main_size ? main_size-used : 0;
        /* In a horizontal LinearLayout gravity positions the group inside
         * unused space. Weighted children consume that space instead. */
        if (!vertical && total_weight == 0.0f && v->gravity) {
            unsigned horizontal = android_resolve_horizontal_gravity(v->gravity, v->rtl) & 7u;
            if (horizontal == 1u) cursor = remaining / 2;
            else if ((!v->rtl && horizontal == 5u) || (v->rtl && horizontal == 3u)) cursor = remaining;
        }
        for (size_t i=0; i<v->child_count; ++i) {
            size_t child=android_text_view_index(g,v->children[i]); struct android_view *c;
            int main, cross, cx, cy, cw, ch, ml,mr,mt,mb, before,after,cross_before,cross_after,cross_limit;
            int x0=(int)(left+pl),y0=(int)(top+pt),x1=x0+(int)innerw,y1=y0+(int)innerh;
            if(child==SIZE_MAX) continue; c=&g->views[child]; main=bases[i];
            if(c->weight > 0.0f && remaining_weight > 0.0f) {
                int extra=(int)((double)remaining*c->weight/remaining_weight+0.5);
                if(extra>remaining) extra=remaining; main+=extra; remaining-=extra; remaining_weight-=c->weight;
            }
            ml=android_margin_cells(c->margin_left,8u); mr=android_margin_cells(c->margin_right,8u);
            mt=android_margin_cells(c->margin_top,19u); mb=android_margin_cells(c->margin_bottom,19u);
            before=vertical?mt:(v->rtl?mr:ml); after=vertical?mb:(v->rtl?ml:mr);
            cross_before=vertical?ml:mt; cross_after=vertical?mr:mb;
            cross_limit=(int)(vertical?innerw:innerh)-cross_before-cross_after;
            if(cross_limit<0) cross_limit=0;
            cross=(vertical?c->width_mode:c->height_mode)==1u ? cross_limit : (int)android_natural(g,child,vertical,depth+1u);
            if(cross>cross_limit) cross=cross_limit;
            cw=vertical?cross:main-before-after; ch=vertical?main-before-after:cross;
            if(cw<0) cw=0; if(ch<0) ch=0;
            cx=x0+(vertical?(v->rtl?(int)innerw-mr-cw:ml):(v->rtl?(int)innerw-cursor-before-cw:cursor+before));
            if (vertical && v->gravity) {
                unsigned horizontal = android_resolve_horizontal_gravity(v->gravity, v->rtl) & 7u;
                if (horizontal == 1u) cx=x0+ml+(cross_limit-cw)/2;
                else if (horizontal == 3u) cx=x0+ml;
                else if (horizontal == 5u) cx=x0+(int)innerw-mr-cw;
            }
            cy=y0+(vertical?cursor+before:cross_before);
            cursor+=main;
            /* Intersection bounds all rendering and hit-test geometry to the parent. */
            if(cx<x0) { cw-=x0-cx; cx=x0; } if(cy<y0) { ch-=y0-cy; cy=y0; }
            if(cx+cw>x1) cw=x1-cx; if(cy+ch>y1) ch=y1-cy;
            if(cw>0 && ch>0) android_styled_layout(g,child,(size_t)cx,(size_t)cy,(size_t)cw,(size_t)ch,depth+1u);
        }
        free(bases);
        v = &g->views[index];
    } else if (innerw && innerh) {
        size_t textleft=left+pl, texttop=top+pt;
        unsigned oldmatch=v->match_width; unsigned oldgravity=v->gravity;
        if(v->kind==ANDROID_TEXT && (v->gravity & 7u)==1u) {
            size_t len=strlen(v->text); if(len<innerw) textleft += (innerw-len)/2u;
        }
        v->match_width=0; v->gravity=0;
        if(v->kind==ANDROID_TEXT) {
            const char *p=v->text; size_t y=texttop; char line[80]; int more;
            size_t line_width=left+pl+innerw-textleft;
            do {
                size_t len=android_text_line(&p,line_width,v->single_line,line,&more);
                for(size_t x=0;x<len;++x) {
                    unsigned char c=(unsigned char)line[x];
                    if(c<32u || c>=127u) c='?';
                    g->view_cells[(y*80u+textleft+x)*2u]=c;
                }
                ++y;
            } while(more && y<top+pt+innerh);
        } else {
            uint8_t prior[80u*25u*2u]; memcpy(prior,g->view_cells,sizeof(prior));
            (void)android_draw_view(g,index,textleft,texttop,depth);
            if (v->kind == ANDROID_SEEKBAR) {
                unsigned right = (unsigned)(left+pl+innerw)*8u;
                if (right < v->track_end + 4u) v->track_end = right >= 4u ? right-4u : 0u;
            }
            for(size_t y=0;y<25u;++y) for(size_t x=0;x<80u;++x)
                if(x<left+pl || x>=left+pl+innerw || y<top+pt || y>=top+pt+innerh)
                    g->view_cells[(y*80u+x)*2u]=prior[(y*80u+x)*2u];
        }
        v->match_width=oldmatch; v->gravity=oldgravity;
    }
    v->x=(unsigned)left*8u; v->y=2u+(unsigned)top*19u; v->width=(unsigned)width*8u; v->height=(unsigned)height*19u;
}

static void android_paint_style(guest_machine *guest, size_t index, uint32_t fg, uint32_t bg, unsigned depth)
{
    struct android_view *view = &guest->views[index];
    size_t x0 = view->x / 8u, y0 = view->y >= 2u ? (view->y - 2u) / 19u : 0u;
    size_t width = view->width / 8u, height = view->height / 19u;
    if (depth >= 16u) return;
    if (view->has_foreground) fg = view->foreground;
    if (view->has_background) bg = view->background;
    for (size_t y = y0; y < y0 + height && y < 25u; ++y) for (size_t x = x0; x < x0 + width && x < 80u; ++x) {
        size_t cell = y * 80u + x;
        guest->view_foreground[cell] = fg; guest->view_background[cell] = bg;
        if (view->text_size) guest->view_text_size[cell] = (uint8_t)(view->text_size > 19u ? 19u : view->text_size);
        if (view->text_style & 1u) guest->view_bold[cell] = 1u;
    }
    for (size_t i = 0; i < view->child_count; ++i) {
        size_t child = android_text_view_index(guest, view->children[i]);
        if (child != SIZE_MAX) android_paint_style(guest, child, fg, bg, depth + 1u);
    }
}

static void android_update_colors(guest_machine *g)
{
    xx_io_device *device; xx_apk apk; size_t used = 0;
    while (used < g->view_count && !g->views[used].foreground_id && !g->views[used].background_id) ++used;
    if (used == g->view_count || !(device = xx_io_file_open(g->apk_path, "rb"))) return;
    xx_apk_init(&apk, device, 0);
    if (xx_apk_handle_base_info(xx_apk_to_format(&apk), NULL)) {
        for (size_t i=0; i<g->view_count; ++i) {
            struct android_view *v=&g->views[i]; uint32_t states=XX_APK_COLOR_STATE_ENABLED;
            if (v->reference==g->pressed_view) states |= XX_APK_COLOR_STATE_PRESSED;
            if (v->checked) states |= XX_APK_COLOR_STATE_CHECKED;
            if (v->foreground_id) (void)xx_apk_resolve_color_for_state(&apk,v->foreground_id,&g->resource_config,g->theme_id,states,&v->foreground);
            if (v->background_id) (void)xx_apk_resolve_color_for_state(&apk,v->background_id,&g->resource_config,g->theme_id,states,&v->background);
        }
    }
    xx_apk_destroy(&apk); xx_io_close(device);
}

#ifdef CX_ANDROID_PIXEL_RENDERER
#include "android_pixel.inc"
#endif

xxemul_status guest_publish_video(guest_machine *guest, xxemul_devices *devices)
{
    size_t index;
    xxemul_video_frame frame = {0};
    if (!guest || !devices) return XXEMUL_STATUS_INVALID_ARGUMENT;
#ifdef CX_ANDROID_PIXEL_RENDERER
    return android_pixel_publish(guest, devices);
#endif
    index = android_text_view_index(guest, guest->content_view);
    if (index == SIZE_MAX) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    for (size_t i = 0; i < guest->view_count; ++i) guest->views[i].width = guest->views[i].height = 0u;
    for (size_t i = 0; i < 80u * 25u; ++i) { guest->view_cells[i * 2u] = ' '; guest->view_cells[i * 2u + 1u] = 0x70u; }
    if (guest->styled || guest->enhanced_layout) android_styled_layout(guest, index, 0u, 0u, 80u, 25u, 0u);
    else (void)android_draw_view(guest, index, 1u, 1u, 0u);
    frame.format = XXEMUL_VIDEO_TEXT_VGA;
    frame.width = 80u; frame.height = 25u; frame.stride = 160u;
    frame.aspect_width = 4u; frame.aspect_height = 3u; frame.pixels = guest->view_cells;
    if (guest->styled) {
        xxemul_status status;
        android_update_colors(guest);
        for (size_t i = 0; i < 80u * 25u; ++i) {
            guest->view_foreground[i] = 0xff000000u;
            guest->view_background[i] = guest->views[index].has_background ? guest->views[index].background : 0xffaaaaaau;
            guest->view_text_size[i] = 19u; guest->view_bold[i] = 0u;
        }
        android_paint_style(guest, index, 0xff000000u, guest->view_background[0], 0u);
        status = xxemul_video_render_argb(&frame, guest->view_pixels, 640u, NULL, NULL);
        if (status != XXEMUL_STATUS_OK) return status;
        for (size_t cy = 0; cy < 25u; ++cy) for (size_t cx = 0; cx < 80u; ++cx) {
            size_t cell = cy * 80u + cx; unsigned char mask[19][8];
            for (size_t y = 0; y < 19u; ++y) for (size_t x = 0; x < 8u; ++x)
                mask[y][x] = (guest->view_pixels[(2u + cy * 19u + y) * 640u + cx * 8u + x] & 0x00ffffffu) == 0u;
            for (size_t y = 0; y < 19u; ++y) for (size_t x = 0; x < 8u; ++x) {
                size_t sy = guest->view_text_size[cell] ? y * 19u / guest->view_text_size[cell] : 19u;
                int ink = sy < 19u && (mask[sy][x] || (guest->view_bold[cell] && x && mask[sy][x-1u]));
                guest->view_pixels[(2u + cy * 19u + y) * 640u + cx * 8u + x] = ink ? guest->view_foreground[cell] : guest->view_background[cell];
            }
        }
        frame.format = XXEMUL_VIDEO_ARGB32; frame.width = 640u; frame.height = 480u; frame.stride = 640u * 4u; frame.pixels = guest->view_pixels;
    }
    return xxemul_devices_publish_frame(devices, &frame);
}

size_t guest_android_view_count(const guest_machine *guest)
{
    return guest ? guest->view_count : 0u;
}

int guest_android_view_info(const guest_machine *guest, size_t index, uint32_t *id, const char **text, int *checked,
                            unsigned *x, unsigned *y, unsigned *width, unsigned *height)
{
    const struct android_view *v;
    if (!guest || index >= guest->view_count || !id || !text || !checked || !x || !y || !width || !height) return 0;
    v=&guest->views[index]; *id=v->id; *text=v->text; *checked=v->checked;
    *x=v->x; *y=v->y; *width=v->width; *height=v->height;
    return 1;
}

int guest_android_view_geometry(const guest_machine *guest, uint32_t id, unsigned *x, unsigned *y, unsigned *width, unsigned *height)
{
    if (!guest || !id || !x || !y || !width || !height) return 0;
    for (size_t i=0; i<guest->view_count; ++i) if (guest->views[i].id==id) {
        const struct android_view *v=&guest->views[i]; *x=v->x; *y=v->y; *width=v->width; *height=v->height; return 1;
    }
    return 0;
}

uint32_t guest_device_caps(const guest_machine *guest)
{
    return guest && guest->interactive ? XXEMUL_DEVICE_MOUSE_ABSOLUTE | XXEMUL_DEVICE_KEYBOARD : 0u;
}

static xxemul_status android_notify(guest_machine *guest, uint32_t listener, const char *name,
                                    const char *prototype, const uint32_t *args, size_t count)
{
    if (!listener) return XXEMUL_STATUS_OK;
    if (count > 3u) return XXEMUL_STATUS_INVALID_ARGUMENT;
    for (size_t i = 0; i < xxemul_dex_method_count(guest->program); ++i) {
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(guest->program, i);
        int matches = 0;
        if (!method->code_units || (method->access_flags & DEX_ACC_STATIC) || strcmp(method->name, name) ||
            strcmp(method->prototype, prototype)) continue;
        xxemul_status status = xxemul_dex_vm_is_instance(guest->vm, listener, method->class_descriptor, &matches);
        if (status != XXEMUL_STATUS_OK) return status;
        if (matches) {
            uint32_t words[4] = {listener, 0, 0, 0};
            xxemul_dex_result result;
            for (size_t n = 0; n < count; ++n) words[n + 1u] = args[n];
            status = xxemul_dex_vm_invoke_with_limit(guest->vm, i, words, count + 1u, APP_CALLBACK_LIMIT, &result);
            if (status == XXEMUL_STATUS_HALTED && guest->state == GUEST_EXITED) return XXEMUL_STATUS_OK;
            if (status != XXEMUL_STATUS_OK) {
                snprintf(guest->error, sizeof(guest->error), "Android callback failed at %s +0x%" PRIx32 ". %s", method->selector, result.pc, result.diagnostic);
                guest->state = GUEST_FAILED;
            }
            return status;
        }
    }
    snprintf(guest->error, sizeof(guest->error), "Android listener has no supported %s method", name);
    guest->state = GUEST_FAILED;
    return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
}

static xxemul_status android_seek_to(guest_machine *guest, struct android_view *view, int x)
{
    int pos, span, value;
    uint32_t args[3];
    if (view->track_end <= view->track_start || view->maximum <= view->minimum) return XXEMUL_STATUS_OK;
    span = (int)(view->track_end - view->track_start);
    pos = x - (int)view->track_start;
    if (pos < 0) pos = 0;
    if (pos > span) pos = span;
    value = view->minimum + (int)(((int64_t)(view->maximum - view->minimum) * pos + span / 2) / span);
    if (value == view->progress) return XXEMUL_STATUS_OK;
    view->progress = value;
    args[0] = view->reference; args[1] = (uint32_t)value; args[2] = 1u;
    return android_notify(guest, view->listener, "onProgressChanged", "(Landroid/widget/SeekBar;IZ)V", args, 3u);
}

/* The scroll view under the pointer, if it has anything to scroll. */
static size_t android_scroll_at(const guest_machine *guest)
{
    for (size_t i = guest->view_count; i-- > 0u;) {
        const struct android_view *v = &guest->views[i];
        if (v->kind == ANDROID_SCROLL && v->scroll_range > 0 && guest->pointer_x >= (int)v->x && guest->pointer_y >= (int)v->y &&
            guest->pointer_x < (int)(v->x + v->width) && guest->pointer_y < (int)(v->y + v->height)) return i;
    }
    return SIZE_MAX;
}

static void android_scroll_by(struct android_view *view, int delta)
{
    view->scroll_y += delta;
    if (view->scroll_y > view->scroll_range) view->scroll_y = view->scroll_range;
    if (view->scroll_y < 0) view->scroll_y = 0;
}

xxemul_status guest_device_input(guest_machine *guest, const xxemul_input_event *event)
{
    if (!guest || !event) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (event->type == XXEMUL_INPUT_POINTER_WHEEL) {
        size_t index = android_scroll_at(guest);
        if (index != SIZE_MAX) android_scroll_by(&guest->views[index], -event->y * 48 / 120);
        return XXEMUL_STATUS_OK;
    }
    if (event->type == XXEMUL_INPUT_RESET) { guest->pressed_view = 0; guest->edit_select_all = 0; return XXEMUL_STATUS_OK; }
    if ((event->type == XXEMUL_INPUT_TEXT || event->type == XXEMUL_INPUT_KEY) && guest->state == GUEST_WAITING) {
        size_t index = android_text_view_index(guest, guest->focused_view);
        if (index == SIZE_MAX || guest->views[index].kind != ANDROID_EDIT) return XXEMUL_STATUS_OK;
        char *text = guest->views[index].text;
        size_t length = strlen(text);
        if (event->type == XXEMUL_INPUT_KEY && event->pressed) {
            if (event->key == 4u && (event->modifiers & XXEMUL_MOD_CTRL)) guest->edit_select_all = 1;
            else if (event->key == 0x2au) {
                if (guest->edit_select_all) text[0] = 0;
                else if (length) { do { --length; } while (length && ((unsigned char)text[length] & 0xc0u) == 0x80u); text[length] = 0; }
                guest->edit_select_all = 0;
            }
        } else if (event->type == XXEMUL_INPUT_TEXT) {
            uint32_t c = event->codepoint;
            unsigned char encoded[4]; size_t bytes;
            if (c < 32u || c == 127u || c > 0x10ffffu || (c >= 0xd800u && c <= 0xdfffu)) return XXEMUL_STATUS_OK;
            if (c < 0x80u) { encoded[0] = (unsigned char)c; bytes = 1u; }
            else if (c < 0x800u) { encoded[0] = (unsigned char)(0xc0u | (c >> 6u)); encoded[1] = (unsigned char)(0x80u | (c & 63u)); bytes = 2u; }
            else if (c < 0x10000u) { encoded[0] = (unsigned char)(0xe0u | (c >> 12u)); encoded[1] = (unsigned char)(0x80u | ((c >> 6u) & 63u)); encoded[2] = (unsigned char)(0x80u | (c & 63u)); bytes = 3u; }
            else { encoded[0] = (unsigned char)(0xf0u | (c >> 18u)); encoded[1] = (unsigned char)(0x80u | ((c >> 12u) & 63u)); encoded[2] = (unsigned char)(0x80u | ((c >> 6u) & 63u)); encoded[3] = (unsigned char)(0x80u | (c & 63u)); bytes = 4u; }
            if (guest->edit_select_all) length = 0u;
            if (bytes >= sizeof(guest->views[index].text) - length) return XXEMUL_STATUS_LIMIT_REACHED;
            memcpy(text + length, encoded, bytes); text[length + bytes] = 0;
            guest->edit_select_all = 0;
        }
        return XXEMUL_STATUS_OK;
    }
    if (event->type == XXEMUL_INPUT_POINTER_ABSOLUTE) {
        size_t active;
        guest->pointer_x = event->x; guest->pointer_y = event->y;
        active = android_text_view_index(guest, guest->pressed_view);
        if (active != SIZE_MAX && guest->views[active].kind == ANDROID_SEEKBAR)
            return android_seek_to(guest, &guest->views[active], event->x);
        /* A press that moves drags the list instead of clicking in it. */
        active = android_text_view_index(guest, guest->scroll_view);
        if (active != SIZE_MAX) {
            int moved = guest->scroll_from - event->y;
            if (moved > 8 || moved < -8 || !guest->pressed_view) {
                guest->pressed_view = 0;
                guest->scroll_from = event->y;
                android_scroll_by(&guest->views[active], moved);
            }
        }
        return XXEMUL_STATUS_OK;
    }
    if (event->type != XXEMUL_INPUT_POINTER_BUTTON || event->button != 1u || guest->state != GUEST_WAITING) return XXEMUL_STATUS_OK;
    if (event->pressed) {
        size_t scroll = android_scroll_at(guest);
        guest->pressed_view = 0;
        guest->scroll_view = scroll != SIZE_MAX ? guest->views[scroll].reference : 0u;
        guest->scroll_from = guest->pointer_y;
        for (size_t i = guest->view_count; i-- > 0u;) {
            const struct android_view *v = &guest->views[i];
            if ((v->clickable || (v->kind == ANDROID_BUTTON && (v->listener || v->action)) || v->kind == ANDROID_EDIT || v->kind == ANDROID_CHECKBOX ||
                 v->kind == ANDROID_RADIO || v->kind == ANDROID_TOGGLE || v->kind == ANDROID_SWITCH || v->kind == ANDROID_SEEKBAR) &&
                guest->pointer_x >= (int)v->x && guest->pointer_y >= (int)v->y &&
                guest->pointer_x < (int)(v->x + v->width) && guest->pointer_y < (int)(v->y + v->height)) {
                guest->pressed_view = v->reference; break;
            }
        }
        size_t active = android_text_view_index(guest, guest->pressed_view);
        if (active != SIZE_MAX && guest->views[active].kind == ANDROID_SEEKBAR) {
            uint32_t argument = guest->views[active].reference;
            xxemul_status status = android_notify(guest, guest->views[active].listener, "onStartTrackingTouch", "(Landroid/widget/SeekBar;)V", &argument, 1u);
            return status == XXEMUL_STATUS_OK ? android_seek_to(guest, &guest->views[active], guest->pointer_x) : status;
        }
        return XXEMUL_STATUS_OK;
    }
    size_t index = android_text_view_index(guest, guest->pressed_view);
    guest->pressed_view = 0;
    guest->scroll_view = 0;
    if (index == SIZE_MAX) return XXEMUL_STATUS_OK;
    struct android_view *view = &guest->views[index];
    if (view->kind == ANDROID_SEEKBAR) {
        uint32_t argument = view->reference;
        return android_notify(guest, view->listener, "onStopTrackingTouch", "(Landroid/widget/SeekBar;)V", &argument, 1u);
    }
    if (guest->pointer_x < (int)view->x || guest->pointer_y < (int)view->y ||
        guest->pointer_x >= (int)(view->x + view->width) || guest->pointer_y >= (int)(view->y + view->height)) return XXEMUL_STATUS_OK;
    if (view->kind == ANDROID_EDIT) { guest->focused_view = view->reference; guest->edit_select_all = 0; return XXEMUL_STATUS_OK; }
    guest->focused_view = 0; guest->edit_select_all = 0;
    guest->app->ui_slices = 0;
    if (view->action) return app_picker_action(guest, index);
    if (view->kind == ANDROID_CHECKBOX) { view->checked = !view->checked; return XXEMUL_STATUS_OK; }
    if (view->kind == ANDROID_TOGGLE) { view->checked = !view->checked; return XXEMUL_STATUS_OK; }
    if (view->kind == ANDROID_SWITCH) {
        uint32_t args[2];
        view->checked = !view->checked; args[0] = view->reference; args[1] = (uint32_t)view->checked;
        return android_notify(guest, view->listener, "onCheckedChanged", "(Landroid/widget/CompoundButton;Z)V", args, 2u);
    }
    if (view->kind == ANDROID_RADIO) {
        size_t parent = android_text_view_index(guest, view->parent);
        if (parent == SIZE_MAX || guest->views[parent].kind != ANDROID_RADIO_GROUP || !view->id)
            return XXEMUL_STATUS_INVALID_ARGUMENT;
        guest->views[parent].checked_id = view->id;
        for (size_t i = 0; i < guest->views[parent].child_count; ++i) {
            size_t sibling = android_text_view_index(guest, guest->views[parent].children[i]);
            if (sibling != SIZE_MAX) guest->views[sibling].checked = sibling == index;
        }
        return XXEMUL_STATUS_OK;
    }
    return android_notify(guest, view->listener, "onClick", "(Landroid/view/View;)V", &view->reference, 1u);
}

