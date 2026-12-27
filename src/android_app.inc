/* SPDX-License-Identifier: MIT */
/* Platform classes of ordinary Android applications: collections, streams,
 * document URIs, a single background thread and AudioTrack. Included by
 * guest.c, whose private guest_machine it extends.
 *
 * The background thread is a coroutine. The host runs it or the UI side, never
 * both, so the interpreter, its heap and the native CPU have one user at a
 * time. It gives way when it blocks and after every slice of native code. */

enum app_kind {
    APP_BUILDER = 1, APP_STREAM, APP_READER, APP_SINK, APP_MAP, APP_SET, APP_ITERATOR,
    APP_URI, APP_INTENT, APP_CURSOR, APP_AUDIO, APP_ATOMIC
};
enum app_uri_kind { APP_URI_FOREIGN, APP_URI_DOCUMENT, APP_URI_TREE, APP_URI_CHILDREN };
enum app_wait { APP_READY, APP_IDLE, APP_SLEEP, APP_AUDIO_ROOM };
enum app_action { APP_PICK_NONE, APP_PICK_CANCEL, APP_PICK_LABEL, APP_PICK_FOLDER, APP_PICK_ENTER, APP_PICK_FILE };
enum {
    APP_TRACKS = 8, APP_AUDIO_RATE = 48000, APP_SLICE_MS = 15, APP_READER_TIMEOUT_MS = 300,
    APP_PICKER_ENTRIES = 2000, APP_UI_SLICES = 1000
};
#define APP_CALLBACK_LIMIT UINT64_C(10000000)
#define APP_BYTES_LIMIT ((size_t)512u * 1024u * 1024u)
#define APP_AUTHORITY "emulator.documents"
#define APP_DIRECTORY_TYPE "vnd.android.document/directory"
#define APP_PICKER_REFERENCE UINT32_C(0xf0000000)

typedef struct app_track {
    float *ring; /* stereo frames at the rate of the track */
    size_t capacity, first, fill;
    double phase;
    uint32_t head;
    int rate, channels, encoding, state; /* AudioTrack.PLAYSTATE_* */
} app_track;

typedef struct app_object {
    uint32_t reference;
    enum app_kind kind;
    char *data; /* bytes, or text ending in a zero byte */
    size_t size, capacity, position;
    uint32_t *items; /* references: map keys and values, set members, cursor columns */
    size_t count, limit;
    char **paths; /* cursor rows */
    uint32_t link;
    int value;
    app_track *track;
} app_object;

typedef struct app_worker {
    xx_thread_t *thread;
    xx_semaphore_t *stopped, *resume;
    xxemul_dex_vm_activity activity;
    uint32_t *queue;
    size_t first, count, capacity;
    enum app_wait wait;
    uint64_t wake_ms, instructions;
    app_track *track;
    int cancel, finished;
} app_worker;

/* Directory listings hold pointers to entries. */
static void app_entry_free(void *element)
{
    xx_fs_entry_free(*(xx_fs_entry_t **)element);
}

typedef struct app_state {
    app_object **slots;
    size_t slot_count, used, bytes;
    uint32_t utf8, root_locale, ignore_case, resolver, executor;
    app_worker worker;
    int on_worker;
    unsigned ui_slices;
    uint32_t *posts;
    size_t post_first, post_count, post_capacity;
    app_track *tracks[APP_TRACKS];
    uint64_t audio_read_ms, audio_clock_ms;
    char **grants; /* host paths that the user chose */
    size_t grant_count;
    char *directory;
    int picking, pick_folder, pick_request;
    uint32_t pick_saved, pick_next;
} app_state;

static uint64_t app_now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER count, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return (uint64_t)(count.QuadPart / frequency.QuadPart * 1000 + count.QuadPart % frequency.QuadPart * 1000 / frequency.QuadPart);
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

static char *app_copy(const char *text)
{
    size_t size = strlen(text) + 1u;
    char *copy = malloc(size);
    if (copy) memcpy(copy, text, size);
    return copy;
}

static int app_push(uint32_t **items, size_t *count, size_t *capacity, uint32_t value)
{
    if (*count == *capacity) {
        size_t wanted = *capacity ? *capacity * 2u : 8u;
        uint32_t *grown = realloc(*items, wanted * sizeof(*grown));
        if (!grown) return 0;
        *items = grown;
        *capacity = wanted;
    }
    (*items)[(*count)++] = value;
    return 1;
}

/* ------------------------------------------------------------ host objects */

static app_object *app_find(const guest_machine *guest, uint32_t reference, enum app_kind kind)
{
    const app_state *app = guest->app;
    if (!reference || !app->slot_count) return NULL;
    for (size_t i = reference * UINT32_C(2654435761) & (app->slot_count - 1u); app->slots[i]; i = (i + 1u) & (app->slot_count - 1u))
        if (app->slots[i]->reference == reference) return app->slots[i]->kind == kind ? app->slots[i] : NULL;
    return NULL;
}

static app_object *app_attach(guest_machine *guest, uint32_t reference, enum app_kind kind)
{
    app_state *app = guest->app;
    app_object *object;
    size_t slot;
    if (app->used * 2u >= app->slot_count) {
        size_t count = app->slot_count ? app->slot_count * 2u : 64u;
        app_object **slots = calloc(count, sizeof(*slots));
        if (!slots) return NULL;
        for (size_t i = 0; i < app->slot_count; ++i) {
            if (!app->slots[i]) continue;
            for (slot = app->slots[i]->reference * UINT32_C(2654435761) & (count - 1u); slots[slot]; slot = (slot + 1u) & (count - 1u)) {}
            slots[slot] = app->slots[i];
        }
        free(app->slots);
        app->slots = slots;
        app->slot_count = count;
    }
    object = calloc(1, sizeof(*object));
    if (!object) return NULL;
    object->reference = reference;
    object->kind = kind;
    for (slot = reference * UINT32_C(2654435761) & (app->slot_count - 1u); app->slots[slot]; slot = (slot + 1u) & (app->slot_count - 1u)) {}
    app->slots[slot] = object;
    ++app->used;
    return object;
}

static app_object *app_new(guest_machine *guest, const char *descriptor, enum app_kind kind, xxemul_status *status)
{
    uint32_t reference;
    app_object *object = NULL;
    *status = xxemul_dex_vm_new_object(guest->vm, descriptor, &reference);
    if (*status == XXEMUL_STATUS_OK && !(object = app_attach(guest, reference, kind))) *status = XXEMUL_STATUS_OUT_OF_MEMORY;
    return object;
}

static void app_release_data(guest_machine *guest, app_object *object)
{
    guest->app->bytes -= object->capacity;
    free(object->data);
    object->data = NULL;
    object->size = object->capacity = object->position = 0;
}

static xxemul_status app_append(guest_machine *guest, app_object *object, const void *bytes, size_t size)
{
    app_state *app = guest->app;
    if (size >= APP_BYTES_LIMIT - object->size) return XXEMUL_STATUS_LIMIT_REACHED;
    if (object->size + size + 1u > object->capacity) {
        size_t capacity = object->capacity ? object->capacity : 32u;
        char *data;
        while (capacity < object->size + size + 1u) capacity *= 2u;
        if (capacity - object->capacity > APP_BYTES_LIMIT * 2u - app->bytes) return XXEMUL_STATUS_LIMIT_REACHED;
        data = realloc(object->data, capacity);
        if (!data) return XXEMUL_STATUS_OUT_OF_MEMORY;
        app->bytes += capacity - object->capacity;
        object->data = data;
        object->capacity = capacity;
    }
    if (size) memcpy(object->data + object->size, bytes, size);
    object->size += size;
    object->data[object->size] = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_token(guest_machine *guest, uint32_t *reference, const char *descriptor)
{
    return *reference ? XXEMUL_STATUS_OK : xxemul_dex_vm_new_object(guest->vm, descriptor, reference);
}

/* ---------------------------------------------------------- class relations */

static const char *const app_parents[][2] = {
    {"Ljava/lang/Throwable;", "Ljava/io/Serializable;"},
    {"Ljava/lang/Exception;", "Ljava/lang/Throwable;"}, {"Ljava/lang/Error;", "Ljava/lang/Throwable;"},
    {"Ljava/lang/RuntimeException;", "Ljava/lang/Exception;"},
    {"Ljava/lang/IllegalStateException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/IllegalArgumentException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/NumberFormatException;", "Ljava/lang/IllegalArgumentException;"},
    {"Ljava/lang/NullPointerException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/ArithmeticException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/ClassCastException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/SecurityException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/NegativeArraySizeException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/IndexOutOfBoundsException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/ArrayIndexOutOfBoundsException;", "Ljava/lang/IndexOutOfBoundsException;"},
    {"Ljava/lang/StringIndexOutOfBoundsException;", "Ljava/lang/IndexOutOfBoundsException;"},
    {"Landroid/content/ActivityNotFoundException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/util/NoSuchElementException;", "Ljava/lang/RuntimeException;"},
    {"Ljava/lang/OutOfMemoryError;", "Ljava/lang/Error;"},
    {"Ljava/io/IOException;", "Ljava/lang/Exception;"}, {"Ljava/io/FileNotFoundException;", "Ljava/io/IOException;"},
    {"Ljava/io/InputStream;", "Ljava/io/Closeable;"}, {"Ljava/io/OutputStream;", "Ljava/io/Closeable;"},
    {"Ljava/io/Closeable;", "Ljava/lang/AutoCloseable;"},
    {"Ljava/io/ByteArrayOutputStream;", "Ljava/io/OutputStream;"},
    {"Ljava/io/Reader;", "Ljava/io/Closeable;"}, {"Ljava/io/InputStreamReader;", "Ljava/io/Reader;"},
    {"Ljava/io/BufferedReader;", "Ljava/io/Reader;"},
    {"Landroid/database/Cursor;", "Ljava/io/Closeable;"},
    {"Ljava/util/HashMap;", "Ljava/util/Map;"}, {"Ljava/util/TreeMap;", "Ljava/util/SortedMap;"},
    {"Ljava/util/SortedMap;", "Ljava/util/Map;"}, {"Ljava/util/Set;", "Ljava/util/Collection;"},
    {"Ljava/util/Collection;", "Ljava/lang/Iterable;"}, {"Ljava/util/Iterator;", NULL}, {"Ljava/util/Comparator;", NULL},
    {"Ljava/util/concurrent/ExecutorService;", "Ljava/util/concurrent/Executor;"},
    {"Ljava/util/concurrent/atomic/AtomicInteger;", "Ljava/lang/Number;"},
    {"Ljava/lang/StringBuilder;", "Ljava/lang/CharSequence;"},
    {"Landroid/widget/ScrollView;", "Landroid/widget/FrameLayout;"}, {"Landroid/widget/FrameLayout;", "Landroid/view/ViewGroup;"},
    {"Landroid/widget/LinearLayout;", "Landroid/view/ViewGroup;"}, {"Landroid/view/ViewGroup;", "Landroid/view/View;"},
    {"Landroid/content/Intent;", NULL}, {"Landroid/net/Uri;", NULL}, {"Landroid/content/ContentResolver;", NULL},
    {"Landroid/media/AudioTrack;", NULL}, {"Ljava/nio/charset/Charset;", NULL}, {"Ljava/util/Locale;", NULL},
};

/* 1 related, 0 both types are known and unrelated, -1 unknown. */
static int app_relationship(const char *source, const char *destination)
{
    int source_known = 0, destination_known = 0;
    for (size_t i = 0; i < sizeof(app_parents) / sizeof(app_parents[0]); ++i) {
        const char *parent = app_parents[i][1];
        if (!strcmp(app_parents[i][0], destination) || (parent && !strcmp(parent, destination))) destination_known = 1;
        if (strcmp(app_parents[i][0], source)) continue;
        source_known = 1;
        if (parent && (!strcmp(parent, destination) || app_relationship(parent, destination) == 1)) return 1;
    }
    return source_known && destination_known ? 0 : -1;
}

/* ------------------------------------------------------------------- text */

/* Each modified UTF-8 sequence is one UTF-16 code unit. */
static size_t app_unit_size(const char *text)
{
    unsigned char lead = (unsigned char)*text;
    size_t size = lead < 0x80u ? 1u : lead < 0xe0u ? 2u : 3u;
    for (size_t i = 1; i < size; ++i) if (!text[i]) return i;
    return size;
}

static uint32_t app_unit(const char **text)
{
    const unsigned char *p = (const unsigned char *)*text;
    size_t size = app_unit_size(*text);
    *text += size;
    return size == 1u ? p[0] : size == 2u ? (uint32_t)(p[0] & 0x1fu) << 6 | (p[1] & 0x3fu) :
           (uint32_t)(p[0] & 0x0fu) << 12 | (uint32_t)(p[1] & 0x3fu) << 6 | (p[2] & 0x3fu);
}

static const char *app_text_at(const char *text, int32_t index)
{
    if (index < 0) return NULL;
    while (index-- > 0) {
        if (!*text) return NULL;
        text += app_unit_size(text);
    }
    return text;
}

/* Latin, Greek and Cyrillic letters; other scripts here have no case or are left alone. */
static uint32_t app_lower(uint32_t c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 0xc0u && c <= 0xdeu && c != 0xd7u) || (c >= 0x391u && c <= 0x3a9u && c != 0x3a2u) || (c >= 0x410u && c <= 0x42fu))
        return c + 32u;
    return c >= 0x400u && c <= 0x40fu ? c + 80u : c;
}

static int app_compare(const char *a, const char *b, int ignore_case)
{
    while (*a && *b) {
        uint32_t x = app_unit(&a), y = app_unit(&b);
        if (ignore_case) { x = app_lower(x); y = app_lower(y); }
        if (x != y) return x < y ? -1 : 1;
    }
    return *a ? 1 : *b ? -1 : 0;
}

static size_t app_put_unit(char *out, uint32_t c)
{
    if (c && c < 0x80u) { out[0] = (char)c; return 1u; }
    if (c < 0x800u) { out[0] = (char)(0xc0u | c >> 6); out[1] = (char)(0x80u | (c & 63u)); return 2u; }
    out[0] = (char)(0xe0u | c >> 12);
    out[1] = (char)(0x80u | ((c >> 6) & 63u));
    out[2] = (char)(0x80u | (c & 63u));
    return 3u;
}

/* Bytes in UTF-8 to a Java string; malformed input becomes U+FFFD. */
static char *app_decode_utf8(const uint8_t *bytes, size_t size)
{
    char *text = malloc(size * 3u + 1u), *out = text;
    if (!text) return NULL;
    for (size_t i = 0; i < size;) {
        uint32_t c = bytes[i++];
        unsigned more = c < 0x80u ? 0u : c >= 0xc2u && c < 0xe0u ? 1u : (c & 0xf0u) == 0xe0u ? 2u : c >= 0xf0u && c < 0xf5u ? 3u : 4u;
        uint32_t least = more == 2u ? 0x800u : more == 3u ? 0x10000u : 0u;
        size_t next = i;
        if (more && more < 4u) {
            c &= 0x3fu >> more;
            while (more && next < size && (bytes[next] & 0xc0u) == 0x80u) { c = c << 6 | (bytes[next++] & 0x3fu); --more; }
        }
        if (more || c < least || (c >= 0xd800u && c < 0xe000u) || c > 0x10ffffu) c = 0xfffdu;
        else i = next;
        if (c >= 0x10000u) {
            out += app_put_unit(out, 0xd800u + ((c - 0x10000u) >> 10));
            c = 0xdc00u + ((c - 0x10000u) & 0x3ffu);
        }
        out += app_put_unit(out, c);
    }
    *out = 0;
    return text;
}

static uint8_t *app_encode_utf8(const char *text, size_t *size)
{
    uint8_t *bytes = malloc(strlen(text) + 1u), *out = bytes;
    if (!bytes) return NULL;
    while (*text) {
        uint32_t c = app_unit(&text);
        if (c >= 0xd800u && c < 0xdc00u && *text) {
            const char *next = text;
            uint32_t low = app_unit(&next);
            if (low >= 0xdc00u && low < 0xe000u) {
                c = 0x10000u + ((c - 0xd800u) << 10) + (low - 0xdc00u);
                text = next;
                *out++ = (uint8_t)(0xf0u | c >> 18);
                *out++ = (uint8_t)(0x80u | ((c >> 12) & 63u));
                *out++ = (uint8_t)(0x80u | ((c >> 6) & 63u));
                *out++ = (uint8_t)(0x80u | (c & 63u));
                continue;
            }
        }
        if (c >= 0xd800u && c < 0xe000u) c = '?';
        if (!c) *out++ = 0;
        else out += app_put_unit((char *)out, c);
    }
    *size = (size_t)(out - bytes);
    return bytes;
}

/* ------------------------------------------------------------- call results */

static xxemul_status app_word(xxemul_dex_value *result, uint32_t value)
{
    result->kind = XXEMUL_DEX_VALUE_WORD;
    result->value = value;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_reference(xxemul_dex_value *result, uint32_t value)
{
    result->kind = XXEMUL_DEX_VALUE_OBJECT;
    result->value = value;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_string(guest_machine *guest, xxemul_dex_value *result, const char *text, size_t size)
{
    uint32_t reference = 0;
    xxemul_status status = XXEMUL_STATUS_OUT_OF_MEMORY;
    char *copy = malloc(size + 1u);
    if (copy) {
        memcpy(copy, text, size);
        copy[size] = 0;
        status = xxemul_dex_vm_new_string(guest->vm, copy, &reference);
        free(copy);
    }
    return status == XXEMUL_STATUS_OK ? app_reference(result, reference) : status;
}

static xxemul_status app_throw(guest_machine *guest, const char *type, const char *message)
{
    return xxemul_dex_vm_throw_new(guest->vm, type, message);
}

static xxemul_status app_strings(guest_machine *guest, xxemul_dex_value *result, const char *text, const char *separator)
{
    int spaces = !strcmp(separator, "\\s+");
    char single = separator[0] == '\\' && separator[1] && !separator[2] && !strchr("dDwWsSbB", separator[1]) ? separator[1] :
                  separator[0] && !separator[1] && !strchr("\\^$.|?*+()[{", separator[0]) ? separator[0] : 0;
    char *copy, *cursor, **parts = NULL;
    size_t count = 0, capacity = 0;
    uint32_t reference = 0;
    xxemul_status status = XXEMUL_STATUS_OK;
    if (single == 't' && separator[0] == '\\') single = '\t';
    if (single == 'n' && separator[0] == '\\') single = '\n';
    if (!spaces && !single) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION; /* other regular expressions */
    if (!(copy = app_copy(text))) return XXEMUL_STATUS_OUT_OF_MEMORY;
    for (cursor = copy;;) {
        char *end = cursor, *next;
        while (*end && !(spaces ? strchr(" \t\n\r\f\v", *end) != NULL : *end == single)) ++end;
        for (next = end; *next && (spaces ? strchr(" \t\n\r\f\v", *next) != NULL : next == end); ++next) {}
        if (count == capacity) {
            char **grown = realloc(parts, (capacity = capacity ? capacity * 2u : 8u) * sizeof(*parts));
            if (!grown) { status = XXEMUL_STATUS_OUT_OF_MEMORY; break; }
            parts = grown;
        }
        parts[count++] = cursor;
        if (next == end) break;
        *end = 0;
        cursor = next;
    }
    if (status == XXEMUL_STATUS_OK) {
        while (count > 1u && !*parts[count - 1u]) --count;
        if (count == 1u && !*parts[0] && *text) count = 0;
        status = xxemul_dex_vm_new_string_array(guest->vm, (const char *const *)parts, count, &reference);
    }
    free(parts);
    free(copy);
    return status == XXEMUL_STATUS_OK ? app_reference(result, reference) : status;
}

/* ------------------------------------------------------- background thread */

static void app_worker_yield(app_worker *worker, enum app_wait wait)
{
    worker->wait = wait;
    xx_semaphore_post(worker->stopped, 1);
    xx_semaphore_wait(worker->resume, XX_WAIT_INFINITE);
}

/* Give way inside a call on the background thread. An error unwinds it. */
static xxemul_status app_pause(guest_machine *guest, enum app_wait wait)
{
    app_worker *worker = &guest->app->worker;
    if (!worker->cancel) app_worker_yield(worker, wait);
    return worker->cancel ? XXEMUL_STATUS_BREAKPOINT : XXEMUL_STATUS_OK;
}

static xxemul_status app_native_yield(void *context)
{
    guest_machine *guest = context;
    if (guest->app->on_worker) return app_pause(guest, APP_READY);
    /* The UI side has nobody to give way to; stop a call that never ends. */
    return ++guest->app->ui_slices > APP_UI_SLICES ? XXEMUL_STATUS_LIMIT_REACHED : XXEMUL_STATUS_OK;
}

static int app_worker_main(void *context)
{
    guest_machine *guest = context;
    app_worker *worker = &guest->app->worker;
    xx_semaphore_wait(worker->resume, XX_WAIT_INFINITE);
    while (!worker->cancel && guest->state != GUEST_FAILED && guest->state != GUEST_EXITED) {
        if (worker->first == worker->count) {
            worker->first = worker->count = 0;
            app_worker_yield(worker, APP_IDLE);
            continue;
        }
        uint32_t task = worker->queue[worker->first++];
        const char *type = xxemul_dex_vm_object_type(guest->vm, task);
        size_t method = xxemul_dex_vm_find_virtual_method(guest->vm, type, "run", "()V");
        xxemul_dex_result result = {0};
        xxemul_status status = XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        if (method != SIZE_MAX) status = xxemul_dex_vm_invoke_with_limit(guest->vm, method, &task, 1u, UINT64_MAX, &result);
        worker->instructions += result.instructions;
        if (status == XXEMUL_STATUS_OK || worker->cancel || guest->state == GUEST_EXITED) continue;
        const xxemul_dex_method_info *where = xxemul_dex_method_info_at(guest->program, result.method_index);
        snprintf(guest->error, sizeof(guest->error), "%s in a background task at %s +0x%" PRIx32 ". %s", xxemul_status_string(status),
                 where ? where->selector : type ? type : "Runnable", result.pc, result.diagnostic);
        guest->state = GUEST_FAILED;
    }
    worker->finished = 1;
    xx_semaphore_post(worker->stopped, 1);
    return 0;
}

static xxemul_status app_execute(guest_machine *guest, uint32_t task)
{
    app_worker *worker = &guest->app->worker;
    if (!task) return app_throw(guest, "Ljava/lang/NullPointerException;", "task");
    if (!worker->thread) {
        if (!worker->stopped) worker->stopped = xx_semaphore_create(0);
        if (!worker->resume) worker->resume = xx_semaphore_create(0);
        if (!worker->stopped || !worker->resume) return XXEMUL_STATUS_OUT_OF_MEMORY;
        worker->wait = APP_IDLE;
        worker->thread = xx_thread_create_ex(app_worker_main, guest, 8u * 1024u * 1024u);
        if (!worker->thread) return XXEMUL_STATUS_OUT_OF_MEMORY;
    }
    return app_push(&worker->queue, &worker->count, &worker->capacity, task) ? XXEMUL_STATUS_OK : XXEMUL_STATUS_OUT_OF_MEMORY;
}

static int app_worker_ready(const app_worker *worker, uint64_t now)
{
    if (!worker->thread || worker->finished) return 0;
    switch (worker->wait) {
    case APP_READY: return 1;
    case APP_IDLE: return worker->first != worker->count;
    case APP_SLEEP: return now >= worker->wake_ms;
    case APP_AUDIO_ROOM: return !worker->track || worker->track->fill < worker->track->capacity;
    }
    return 0;
}

static void app_worker_step(guest_machine *guest)
{
    app_state *app = guest->app;
    app->on_worker = 1;
    xxemul_dex_vm_exchange(guest->vm, &app->worker.activity);
    xx_semaphore_post(app->worker.resume, 1);
    xx_semaphore_wait(app->worker.stopped, XX_WAIT_INFINITE);
    xxemul_dex_vm_exchange(guest->vm, &app->worker.activity);
    app->on_worker = 0;
}

static void app_destroy(guest_machine *guest)
{
    app_state *app = guest->app;
    if (!app) return;
    if (app->worker.thread) {
        app->worker.cancel = 1;
        if (!app->worker.finished) app_worker_step(guest);
        xx_thread_join(app->worker.thread, NULL);
    }
    if (app->worker.stopped) xx_semaphore_destroy(app->worker.stopped);
    if (app->worker.resume) xx_semaphore_destroy(app->worker.resume);
    for (size_t i = 0; i < app->slot_count; ++i) {
        app_object *object = app->slots[i];
        if (!object) continue;
        if (object->paths) for (size_t row = 0; row < object->size; ++row) free(object->paths[row]);
        if (object->track) free(object->track->ring);
        free(object->track);
        free(object->paths);
        free(object->items);
        free(object->data);
        free(object);
    }
    for (size_t i = 0; i < app->grant_count; ++i) free(app->grants[i]);
    free(app->grants);
    free(app->slots);
    free(app->worker.queue);
    free(app->posts);
    free(app->directory);
    free(app);
    guest->app = NULL;
}

/* ------------------------------------------------------------------ audio */

/* Mix up to `frames` mono frames at the output rate. NULL drops the sound. */
static size_t app_audio_take(app_state *app, int16_t *samples, size_t frames)
{
    size_t produced = 0;
    for (size_t i = 0; i < frames; ++i) {
        float sum = 0.0f;
        int sounding = 0;
        for (size_t t = 0; t < APP_TRACKS; ++t) {
            app_track *track = app->tracks[t];
            const float *now;
            if (!track || track->state != 3 || !track->fill) continue;
            sounding = 1;
            now = track->ring + track->first * 2u;
            float value = (now[0] + now[1]) * 0.5f;
            if (track->rate != APP_AUDIO_RATE && track->fill > 1u) {
                const float *next = track->ring + (track->first + 1u) % track->capacity * 2u;
                value += ((next[0] + next[1]) * 0.5f - value) * (float)track->phase;
            }
            sum += value;
            for (track->phase += (double)track->rate / APP_AUDIO_RATE; track->phase >= 1.0; track->phase -= 1.0) {
                if (!track->fill) continue;
                track->first = (track->first + 1u) % track->capacity;
                --track->fill;
                ++track->head;
            }
        }
        if (!sounding) break;
        if (samples) {
            float scaled = sum * 32767.0f;
            samples[i] = (int16_t)(scaled > 32767.0f ? 32767.0f : scaled < -32768.0f ? -32768.0f : scaled);
        }
        ++produced;
    }
    return produced;
}

/* Without a reader, such as a console run, the sound plays to nobody in real time. */
static void app_audio_clock(app_state *app, uint64_t now)
{
    uint64_t elapsed = now - app->audio_clock_ms;
    app->audio_clock_ms = now;
    if (now - app->audio_read_ms > APP_READER_TIMEOUT_MS)
        (void)app_audio_take(app, NULL, (size_t)(elapsed > 1000u ? 1000u : elapsed) * (APP_AUDIO_RATE / 1000u));
}

size_t guest_audio_read(guest_machine *guest, int16_t *samples, size_t frames)
{
    if (!guest || !samples) return 0;
    guest->app->audio_read_ms = app_now_ms();
    return app_audio_take(guest->app, samples, frames);
}

void guest_audio_discard(guest_machine *guest)
{
    if (guest) guest->app->audio_read_ms = 0; /* the clock takes over */
}

void guest_audio_idle(guest_machine *guest, size_t instructions)
{
    (void)guest;
    (void)instructions;
}

static xxemul_status app_audio_write(guest_machine *guest, app_track *track, const uint32_t *words, int blocking, xxemul_dex_value *result)
{
    size_t length, width = track->encoding == 4 ? 4u : 2u, step = (size_t)track->channels, done = 0;
    int32_t offset = signed_word(words[2]), count = signed_word(words[3]);
    xxemul_status status = xxemul_dex_vm_array_length(guest->vm, words[1], &length);
    if (status != XXEMUL_STATUS_OK) return status;
    if (!track->ring) return app_word(result, (uint32_t)-3); /* ERROR_INVALID_OPERATION */
    if (offset < 0 || count < 0 || (size_t)offset > length || (size_t)count > length - (size_t)offset)
        return app_word(result, (uint32_t)-2); /* ERROR_BAD_VALUE */
    count -= count % track->channels;
    while (done < (size_t)count) {
        uint8_t raw[2048];
        size_t frames = ((size_t)count - done) / step, room = track->capacity - track->fill;
        if (!room) {
            if (!blocking) break;
            if (!guest->app->on_worker) { /* the UI side waits for the sound itself */
                xx_thread_sleep(1);
                app_audio_clock(guest->app, app_now_ms());
                if (track->state != 3) break;
                continue;
            }
            guest->app->worker.track = track;
            if ((status = app_pause(guest, APP_AUDIO_ROOM)) != XXEMUL_STATUS_OK) return status;
            if (!track->ring) break; /* released meanwhile */
            continue;
        }
        if (frames > room) frames = room;
        if (frames > sizeof(raw) / width / step) frames = sizeof(raw) / width / step;
        status = xxemul_dex_vm_read_array(guest->vm, words[1], (size_t)offset + done, raw, frames * step);
        if (status != XXEMUL_STATUS_OK) return status;
        for (size_t i = 0; i < frames; ++i) {
            float *slot = track->ring + (track->first + track->fill) % track->capacity * 2u;
            for (size_t channel = 0; channel < 2u; ++channel) {
                const uint8_t *at = raw + (i * step + (step == 2u ? channel : 0u)) * width;
                if (width == 4u) {
                    uint32_t bits = at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
                    memcpy(&slot[channel], &bits, sizeof(bits));
                } else slot[channel] = (float)(int16_t)(at[0] | at[1] << 8) / 32768.0f;
            }
            ++track->fill;
        }
        done += frames * step;
    }
    return app_word(result, (uint32_t)done);
}

static xxemul_status app_audio(guest_machine *guest, const char *name, const char *prototype, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_state *app = guest->app;
    app_object *object;
    app_track *track;
    if (!strcmp(name, "getMinBufferSize") && !strcmp(prototype, "(III)I")) {
        int stereo = words[1] == 12u, wide = words[2] == 4u;
        if (words[0] < 4000u || words[0] > 192000u || (!stereo && words[1] != 4u) || (!wide && words[2] != 2u)) return app_word(result, (uint32_t)-2);
        return app_word(result, words[0] / 25u * (stereo ? 2u : 1u) * (wide ? 4u : 2u));
    }
    object = app_find(guest, words[0], APP_AUDIO);
    if (!strcmp(name, "<init>") && !strcmp(prototype, "(IIIIII)V")) {
        size_t slot = 0, frame = (words[3] == 12u ? 2u : 1u) * (words[4] == 4u ? 4u : 2u);
        if (object || words[2] < 4000u || words[2] > 192000u || (words[3] != 12u && words[3] != 4u) || (words[4] != 4u && words[4] != 2u) ||
            words[5] < frame || words[5] > 64u * 1024u * 1024u || words[6] != 1u)
            return app_throw(guest, "Ljava/lang/IllegalArgumentException;", "Unsupported AudioTrack configuration");
        while (slot < APP_TRACKS && app->tracks[slot]) ++slot;
        if (slot == APP_TRACKS) return app_throw(guest, "Ljava/lang/IllegalStateException;", "Too many AudioTracks");
        if (!(object = app_attach(guest, words[0], APP_AUDIO)) || !(track = calloc(1, sizeof(*track)))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        object->track = track;
        track->rate = signed_word(words[2]);
        track->channels = words[3] == 12u ? 2 : 1;
        track->encoding = signed_word(words[4]);
        track->state = 1;
        track->capacity = words[5] / frame;
        if (!(track->ring = malloc(track->capacity * 2u * sizeof(float)))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        app->tracks[slot] = track;
        return XXEMUL_STATUS_OK;
    }
    if (!object || !(track = object->track)) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!strcmp(name, "getPlayState")) return app_word(result, (uint32_t)track->state);
    if (!strcmp(name, "getPlaybackHeadPosition")) return app_word(result, track->head);
    if (!strcmp(name, "play") || !strcmp(name, "pause")) {
        if (!track->ring) return app_throw(guest, "Ljava/lang/IllegalStateException;", "AudioTrack is released");
        track->state = name[1] == 'l' ? 3 : 2;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(name, "stop") || !strcmp(name, "release")) {
        track->state = 1;
        track->fill = 0;
        if (name[0] == 'r') {
            free(track->ring);
            track->ring = NULL;
            for (size_t i = 0; i < APP_TRACKS; ++i) if (app->tracks[i] == track) app->tracks[i] = NULL;
        }
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(name, "write") && ((track->encoding == 4 && count == 5u && !strcmp(prototype, "([FIII)I")) ||
                                   (track->encoding == 2 && count == 4u && !strcmp(prototype, "([SII)I"))))
        return app_audio_write(guest, track, words, count == 4u || !words[4], result);
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

/* -------------------------------------------------------------- documents */

static int app_granted(const app_state *app, const char *path)
{
    for (const char *p = path; *p; ++p) /* no way back up out of a chosen folder */
        if (p[0] == '.' && p[1] == '.' && (p == path || xx_fs_is_separator(p[-1])) && (!p[2] || xx_fs_is_separator(p[2]))) return 0;
    for (size_t i = 0; i < app->grant_count; ++i) {
        size_t length = strlen(app->grants[i]);
        if (strncmp(path, app->grants[i], length)) continue;
        if (!path[length] || xx_fs_is_separator(path[length]) || (length && xx_fs_is_separator(path[length - 1u]))) return 1;
    }
    return 0;
}

static app_object *app_new_uri(guest_machine *guest, enum app_uri_kind kind, const char *path, xxemul_status *status)
{
    app_object *uri = app_new(guest, "Landroid/net/Uri;", APP_URI, status);
    if (!uri) return NULL;
    uri->value = kind;
    *status = app_append(guest, uri, path, strlen(path));
    return *status == XXEMUL_STATUS_OK ? uri : NULL;
}

static const char *app_leaf(const char *path)
{
    const char *leaf = path;
    for (; *path; ++path) if (xx_fs_is_separator(*path) && path[1]) leaf = path + 1;
    return leaf;
}

static xxemul_status app_query(guest_machine *guest, const uint32_t *words, xxemul_dex_value *result)
{
    static const char *const known[] = {"_display_name", "document_id", "mime_type", "_size"};
    app_object *uri = app_find(guest, words[1], APP_URI), *cursor;
    size_t columns = 0;
    xxemul_status status;
    if (!uri) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (uri->value == APP_URI_FOREIGN) return app_reference(result, 0); /* no such provider */
    if (!app_granted(guest->app, uri->data)) return app_throw(guest, "Ljava/lang/SecurityException;", "No permission for this document");
    if (!words[2]) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    if ((status = xxemul_dex_vm_array_length(guest->vm, words[2], &columns)) != XXEMUL_STATUS_OK) return status;
    if (!(cursor = app_new(guest, "Landroid/database/Cursor;", APP_CURSOR, &status))) return status;
    for (size_t i = 0; i < columns; ++i) {
        uint64_t reference;
        const char *name;
        uint32_t column = 0;
        if ((status = xxemul_dex_vm_get_element(guest->vm, words[2], i, &reference)) != XXEMUL_STATUS_OK) return status;
        name = xxemul_dex_vm_get_string(guest->vm, (uint32_t)reference);
        while (column < 4u && (!name || strcmp(name, known[column]))) ++column;
        if (!app_push(&cursor->items, &cursor->count, &cursor->limit, column)) return XXEMUL_STATUS_OUT_OF_MEMORY;
    }
    if (uri->value == APP_URI_CHILDREN) {
        xx_list_t list;
        if (!xx_fs_is_dir(uri->data)) return app_reference(result, 0);
        if (!xx_list_init(&list, sizeof(xx_fs_entry_t *), app_entry_free)) return XXEMUL_STATUS_OUT_OF_MEMORY;
        if (xx_fs_list_dir_nofollow(uri->data, &list, XX_FS_SORT_NAME) && xx_list_count(&list)) {
            cursor->paths = calloc(xx_list_count(&list), sizeof(char *));
            for (size_t i = 0; cursor->paths && i < xx_list_count(&list); ++i) {
                const xx_fs_entry_t *entry = *(xx_fs_entry_t **)xx_list_at(&list, i);
                if ((cursor->paths[cursor->size] = app_copy(entry->path))) ++cursor->size;
            }
        }
        xx_list_cleanup(&list);
    } else if (xx_fs_exists(uri->data) && (cursor->paths = calloc(1, sizeof(char *))) && (cursor->paths[0] = app_copy(uri->data))) cursor->size = 1u;
    return app_reference(result, cursor->reference);
}

static xxemul_status app_cursor(guest_machine *guest, const char *name, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_object *cursor = app_find(guest, words[0], APP_CURSOR);
    if (!cursor) return XXEMUL_STATUS_INVALID_ARGUMENT;
    /* position is the row after the current one: 0 is before the first row. */
    if (!strcmp(name, "moveToFirst")) { cursor->position = cursor->size ? 1u : 0u; return app_word(result, cursor->size != 0); }
    if (!strcmp(name, "moveToNext")) {
        if (cursor->position <= cursor->size) ++cursor->position;
        return app_word(result, cursor->position <= cursor->size);
    }
    if (!strcmp(name, "getCount")) return app_word(result, (uint32_t)cursor->size);
    if (!strcmp(name, "close")) return XXEMUL_STATUS_OK;
    if (!strcmp(name, "getString") && count == 2u) {
        const char *path, *text = NULL;
        if (!cursor->position || cursor->position > cursor->size || words[1] >= cursor->count)
            return app_throw(guest, "Ljava/lang/IndexOutOfBoundsException;", "Cursor position or column");
        path = cursor->paths[cursor->position - 1u];
        switch (cursor->items[words[1]]) {
        case 0: text = app_leaf(path); break;
        case 1: text = path; break;
        case 2: text = xx_fs_is_dir(path) ? APP_DIRECTORY_TYPE : "application/octet-stream"; break;
        default: break;
        }
        return text ? app_string(guest, result, text, strlen(text)) : app_reference(result, 0);
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_open_stream(guest_machine *guest, uint32_t reference, xxemul_dex_value *result)
{
    app_object *uri = app_find(guest, reference, APP_URI), *stream;
    xx_io_device *device;
    xxemul_status status;
    uint8_t *buffer;
    int64_t got;
    if (!uri) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (uri->value != APP_URI_DOCUMENT || !xx_fs_is_file(uri->data)) return app_throw(guest, "Ljava/io/FileNotFoundException;", uri->data);
    if (!app_granted(guest->app, uri->data)) return app_throw(guest, "Ljava/lang/SecurityException;", "No permission for this document");
    if (!(device = xx_io_file_open(uri->data, "rb"))) return app_throw(guest, "Ljava/io/FileNotFoundException;", uri->data);
    stream = app_new(guest, "Ljava/io/InputStream;", APP_STREAM, &status);
    buffer = stream ? malloc(65536u) : NULL;
    if (stream && !buffer) status = XXEMUL_STATUS_OUT_OF_MEMORY;
    while (status == XXEMUL_STATUS_OK && (got = xx_io_read(device, buffer, 65536u)) > 0) status = app_append(guest, stream, buffer, (size_t)got);
    free(buffer);
    xx_io_close(device);
    if (status == XXEMUL_STATUS_LIMIT_REACHED) return app_throw(guest, "Ljava/io/IOException;", "Document is too large");
    return status == XXEMUL_STATUS_OK ? app_reference(result, stream->reference) : status;
}

/* The picker is a view tree of its own, so every display draws and clicks it. */
static uint32_t app_picker_view(guest_machine *guest, uint32_t parent, enum android_view_kind kind, enum app_action action, const char *text, const char *path)
{
    uint32_t reference = APP_PICKER_REFERENCE + ++guest->app->pick_next;
    size_t index = android_view_new(guest, reference);
    if (index == SIZE_MAX) return 0;
    struct android_view *view = &guest->views[index];
    view->kind = kind;
    view->vertical = 1;
    view->action = action;
    android_view_text(view, text);
    if (path && !(view->path = app_copy(path))) return 0;
    if (parent && !android_view_attach(guest, parent, reference)) return 0;
    return reference;
}

static void app_picker_clear(guest_machine *guest)
{
    for (size_t i = 0; i < guest->view_count; ++i) if (guest->views[i].action) android_view_free(&guest->views[i]);
}

static int app_picker_list(guest_machine *guest)
{
    app_state *app = guest->app;
    char title[1024];
    uint32_t root, scroll, list;
    size_t shown = 0;
    int drives = !app->directory[0];
    app_picker_clear(guest);
    snprintf(title, sizeof(title), "%s\n%s", app->pick_folder ? "Choose a folder" : "Choose a document", drives ? "Drives" : app->directory);
    root = app_picker_view(guest, 0, ANDROID_LINEAR, APP_PICK_LABEL, "", NULL);
    if (!root || !app_picker_view(guest, root, ANDROID_TEXT, APP_PICK_LABEL, title, NULL) ||
        !app_picker_view(guest, root, ANDROID_BUTTON, APP_PICK_CANCEL, "Cancel", NULL)) return 0;
    if (app->pick_folder && !drives && !app_picker_view(guest, root, ANDROID_BUTTON, APP_PICK_FOLDER, "Use this folder", NULL)) return 0;
    scroll = app_picker_view(guest, root, ANDROID_SCROLL, APP_PICK_LABEL, "", NULL);
    list = scroll ? app_picker_view(guest, scroll, ANDROID_LINEAR, APP_PICK_LABEL, "", NULL) : 0;
    if (!list) return 0;
    if (drives) {
#ifdef _WIN32
        DWORD present = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            char drive[4] = {(char)('A' + i), ':', '\\', 0};
            if ((present >> i & 1u) && !app_picker_view(guest, list, ANDROID_BUTTON, APP_PICK_ENTER, drive, drive)) return 0;
        }
#endif
    } else {
        xx_list_t entries;
        char *parent = xx_fs_path_dir(app->directory);
        int okay = 1;
        /* Above a drive root is the list of drives; "/" is the top elsewhere. */
#ifdef _WIN32
        const char *up = parent && *parent && strcmp(parent, app->directory) && strlen(app->directory) > 3u ? parent : "";
        char root_path[4];
        if (strlen(up) == 2u && up[1] == ':') { snprintf(root_path, sizeof(root_path), "%s\\", up); up = root_path; }
        okay = app_picker_view(guest, list, ANDROID_BUTTON, APP_PICK_ENTER, "..", up) != 0;
#else
        if (strcmp(app->directory, "/")) okay = app_picker_view(guest, list, ANDROID_BUTTON, APP_PICK_ENTER, "..", parent && *parent ? parent : "/") != 0;
#endif
        xx_str_free(parent);
        if (!okay || !xx_list_init(&entries, sizeof(xx_fs_entry_t *), app_entry_free)) return 0;
        (void)xx_fs_list_dir_sorted(app->directory, &entries, XX_FS_SORT_DIRS_FIRST);
        for (size_t i = 0; okay && i < xx_list_count(&entries) && shown < APP_PICKER_ENTRIES; ++i) {
            const xx_fs_entry_t *entry = *(xx_fs_entry_t **)xx_list_at(&entries, i);
            int directory = entry->type == XX_FS_ENTRY_DIR;
            char label[1024];
            if (!directory && app->pick_folder) continue;
            snprintf(label, sizeof(label), "%s%s", entry->name, directory ? "/" : "");
            okay = app_picker_view(guest, list, ANDROID_BUTTON, directory ? APP_PICK_ENTER : APP_PICK_FILE, label, entry->path) != 0;
            ++shown;
        }
        if (okay && shown == APP_PICKER_ENTRIES) okay = app_picker_view(guest, list, ANDROID_TEXT, APP_PICK_LABEL, "More entries are not shown", NULL) != 0;
        xx_list_cleanup(&entries);
        if (!okay) return 0;
    }
    guest->content_view = root;
    return 1;
}

static xxemul_status app_picker_finish(guest_machine *guest, const char *path)
{
    app_state *app = guest->app;
    uint32_t words[4] = {guest->activity, (uint32_t)app->pick_request, 0, 0};
    xxemul_status status = XXEMUL_STATUS_OK;
    if (path) {
        char *copy = app_copy(path), **grants = realloc(app->grants, (app->grant_count + 1u) * sizeof(*grants));
        app_object *uri, *intent;
        if (grants) app->grants = grants;
        if (!copy || !grants) { free(copy); return XXEMUL_STATUS_OUT_OF_MEMORY; }
        app->grants[app->grant_count++] = copy;
        if (!(uri = app_new_uri(guest, app->pick_folder ? APP_URI_TREE : APP_URI_DOCUMENT, copy, &status)) ||
            !(intent = app_new(guest, "Landroid/content/Intent;", APP_INTENT, &status))) return status;
        intent->link = uri->reference;
        words[2] = UINT32_MAX; /* RESULT_OK */
        words[3] = intent->reference;
    }
    guest->content_view = app->pick_saved;
    app->picking = 0;
    app_picker_clear(guest);
    size_t method = xxemul_dex_vm_find_virtual_method(guest->vm, xxemul_dex_vm_object_type(guest->vm, guest->activity), "onActivityResult",
                                                      "(IILandroid/content/Intent;)V");
    if (method == SIZE_MAX) return XXEMUL_STATUS_OK;
    xxemul_dex_result result;
    status = xxemul_dex_vm_invoke_with_limit(guest->vm, method, words, 4u, APP_CALLBACK_LIMIT, &result);
    if (status != XXEMUL_STATUS_OK && guest->state != GUEST_EXITED) {
        snprintf(guest->error, sizeof(guest->error), "onActivityResult failed at +0x%" PRIx32 ". %s", result.pc, result.diagnostic);
        guest->state = GUEST_FAILED;
    }
    return status;
}

static xxemul_status app_picker_action(guest_machine *guest, size_t index)
{
    enum app_action action = (enum app_action)guest->views[index].action;
    char *path = guest->views[index].path ? app_copy(guest->views[index].path) : NULL;
    xxemul_status status = XXEMUL_STATUS_OK;
    if (action == APP_PICK_CANCEL) status = app_picker_finish(guest, NULL);
    else if (action == APP_PICK_FOLDER) status = app_picker_finish(guest, guest->app->directory);
    else if (action == APP_PICK_FILE && path) status = app_picker_finish(guest, path);
    else if (action == APP_PICK_ENTER && path) {
        free(guest->app->directory);
        guest->app->directory = path;
        return app_picker_list(guest) ? XXEMUL_STATUS_OK : XXEMUL_STATUS_OUT_OF_MEMORY;
    }
    free(path);
    return status;
}

static xxemul_status app_start_activity(guest_machine *guest, uint32_t reference, uint32_t request)
{
    app_state *app = guest->app;
    app_object *intent = app_find(guest, reference, APP_INTENT);
    const char *action = intent && intent->data ? intent->data : "";
    int folder = !strcmp(action, "android.intent.action.OPEN_DOCUMENT_TREE");
    if (!folder && strcmp(action, "android.intent.action.OPEN_DOCUMENT") && strcmp(action, "android.intent.action.GET_CONTENT"))
        return app_throw(guest, "Landroid/content/ActivityNotFoundException;", action);
    if (app->picking || !guest->interactive) return XXEMUL_STATUS_OK; /* nobody is there to choose */
    app->picking = 1;
    app->pick_folder = folder;
    app->pick_request = signed_word(request);
    app->pick_saved = guest->content_view;
    return app_picker_list(guest) ? XXEMUL_STATUS_OK : XXEMUL_STATUS_OUT_OF_MEMORY;
}

/* ------------------------------------------------------------ class library */

static int app_same(guest_machine *guest, const app_object *map, uint32_t a, uint32_t b, int *order)
{
    const char *x = xxemul_dex_vm_get_string(guest->vm, a), *y = xxemul_dex_vm_get_string(guest->vm, b);
    *order = x && y ? app_compare(x, y, map->value == 2) : a == b ? 0 : a < b ? -1 : 1;
    return !*order;
}

/* Keys and values alternate. value: 0 hash map (insertion order), 1 sorted, 2 sorted without case. */
static xxemul_status app_map(guest_machine *guest, const char *name, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_object *map = app_find(guest, words[0], APP_MAP), *set;
    size_t at = 0;
    int order = 1, found = 0;
    uint32_t old;
    xxemul_status status;
    if (!strcmp(name, "<init>") && !map) {
        if (!(map = app_attach(guest, words[0], APP_MAP))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        if (count == 2u && words[1] != guest->app->ignore_case) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        map->value = count == 2u ? 2 : !strcmp(xxemul_dex_vm_object_type(guest->vm, words[0]), "Ljava/util/TreeMap;");
        return XXEMUL_STATUS_OK;
    }
    if (!map) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!strcmp(name, "clear")) { map->count = 0; return XXEMUL_STATUS_OK; }
    if (!strcmp(name, "size")) return app_word(result, (uint32_t)(map->count / 2u));
    if (!strcmp(name, "isEmpty")) return app_word(result, !map->count);
    if (!strcmp(name, "keySet")) {
        if (!(set = app_new(guest, "Ljava/util/Set;", APP_SET, &status))) return status;
        set->link = map->reference;
        return app_reference(result, set->reference);
    }
    if (count < 2u) { *handled = 0; return XXEMUL_STATUS_OK; }
    for (at = 0; at < map->count; at += 2u) {
        found = app_same(guest, map, map->items[at], words[1], &order);
        if (found || (map->value && order > 0)) break;
    }
    old = found ? map->items[at + 1u] : 0;
    if (!strcmp(name, "get")) return app_reference(result, old);
    if (!strcmp(name, "containsKey")) return app_word(result, (uint32_t)found);
    if (!strcmp(name, "remove")) {
        if (found) {
            memmove(map->items + at, map->items + at + 2u, (map->count - at - 2u) * sizeof(*map->items));
            map->count -= 2u;
        }
        return app_reference(result, old);
    }
    if (!strcmp(name, "put") && count == 3u) {
        if (found) map->items[at + 1u] = words[2];
        else {
            if (!app_push(&map->items, &map->count, &map->limit, 0) || !app_push(&map->items, &map->count, &map->limit, 0)) return XXEMUL_STATUS_OUT_OF_MEMORY;
            memmove(map->items + at + 2u, map->items + at, (map->count - 2u - at) * sizeof(*map->items));
            map->items[at] = words[1];
            map->items[at + 1u] = words[2];
        }
        return app_reference(result, old);
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_iterate(guest_machine *guest, const char *name, const uint32_t *words, xxemul_dex_value *result, int *handled)
{
    app_object *object = app_find(guest, words[0], APP_SET), *map, *iterator;
    xxemul_status status;
    if (object && !strcmp(name, "iterator")) {
        if (!(map = app_find(guest, object->link, APP_MAP))) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (!(iterator = app_new(guest, "Ljava/util/Iterator;", APP_ITERATOR, &status))) return status;
        for (size_t i = 0; i < map->count; i += 2u)
            if (!app_push(&iterator->items, &iterator->count, &iterator->limit, map->items[i])) return XXEMUL_STATUS_OUT_OF_MEMORY;
        return app_reference(result, iterator->reference);
    }
    if ((object = app_find(guest, words[0], APP_ITERATOR))) {
        if (!strcmp(name, "hasNext")) return app_word(result, object->position < object->count);
        if (!strcmp(name, "next"))
            return object->position < object->count ? app_reference(result, object->items[object->position++]) :
                                                      app_throw(guest, "Ljava/util/NoSuchElementException;", "next");
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_text(guest_machine *guest, const char *name, const char *prototype, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    const char *text = xxemul_dex_vm_get_string(guest->vm, words[0]);
    const char *other = count > 1u ? xxemul_dex_vm_get_string(guest->vm, words[1]) : NULL;
    xxemul_status status;
    if (!strcmp(name, "<init>") && !strcmp(prototype, "([BLjava/nio/charset/Charset;)V")) {
        size_t size;
        uint8_t *bytes;
        char *decoded;
        if (words[2] != guest->app->utf8) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        if ((status = xxemul_dex_vm_array_length(guest->vm, words[1], &size)) != XXEMUL_STATUS_OK) return status;
        if (!(bytes = malloc(size + 1u))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        status = xxemul_dex_vm_read_byte_array(guest->vm, words[1], 0, bytes, size);
        if (status == XXEMUL_STATUS_OK) {
            decoded = app_decode_utf8(bytes, size);
            status = decoded ? xxemul_dex_vm_init_string(guest->vm, words[0], decoded) : XXEMUL_STATUS_OUT_OF_MEMORY;
            free(decoded);
        }
        free(bytes);
        return status;
    }
    if (!text) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!strcmp(name, "equals")) return app_word(result, other && !strcmp(text, other));
    if (!strcmp(name, "equalsIgnoreCase")) return app_word(result, other && !app_compare(text, other, 1));
    if (!strcmp(name, "isEmpty")) return app_word(result, !*text);
    if (!strcmp(name, "toString")) return app_reference(result, words[0]);
    if (!strcmp(name, "length")) {
        uint32_t length = 0;
        for (; *text; text += app_unit_size(text)) ++length;
        return app_word(result, length);
    }
    if (!strcmp(name, "contains")) return other ? app_word(result, strstr(text, other) != NULL) : app_throw(guest, "Ljava/lang/NullPointerException;", "contains");
    if (!strcmp(name, "indexOf") && !strcmp(prototype, "(I)I")) {
        for (uint32_t index = 0; *text; ++index) if (app_unit(&text) == words[1]) return app_word(result, index);
        return app_word(result, UINT32_MAX);
    }
    if (!strcmp(name, "substring")) {
        const char *start = app_text_at(text, signed_word(words[1])), *end = count == 3u ? app_text_at(text, signed_word(words[2])) : text + strlen(text);
        if (!start || !end || end < start) return app_throw(guest, "Ljava/lang/StringIndexOutOfBoundsException;", "substring");
        return app_string(guest, result, start, (size_t)(end - start));
    }
    if (!strcmp(name, "trim")) {
        const char *end = text + strlen(text);
        while (*text && (unsigned char)*text <= ' ') ++text;
        while (end > text && (unsigned char)end[-1] <= ' ') --end;
        return app_string(guest, result, text, (size_t)(end - text));
    }
    if (!strcmp(name, "toLowerCase")) {
        char *lower = malloc(strlen(text) * 3u + 1u), *out = lower;
        if (!lower) return XXEMUL_STATUS_OUT_OF_MEMORY;
        while (*text) out += app_put_unit(out, app_lower(app_unit(&text)));
        status = app_string(guest, result, lower, (size_t)(out - lower));
        free(lower);
        return status;
    }
    if (!strcmp(name, "split") && !strcmp(prototype, "(Ljava/lang/String;)[Ljava/lang/String;") && other) return app_strings(guest, result, text, other);
    if (!strcmp(name, "getBytes") && !strcmp(prototype, "(Ljava/nio/charset/Charset;)[B")) {
        size_t size = 0;
        uint32_t reference = 0;
        uint8_t *bytes;
        if (words[1] != guest->app->utf8) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        if (!(bytes = app_encode_utf8(text, &size))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        status = xxemul_dex_vm_new_byte_array(guest->vm, bytes, size, &reference);
        free(bytes);
        return status == XXEMUL_STATUS_OK ? app_reference(result, reference) : status;
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_builder(guest_machine *guest, const char *name, const char *prototype, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_object *builder = app_find(guest, words[0], APP_BUILDER);
    char number[32];
    const char *part = NULL;
    xxemul_status status;
    if (!strcmp(name, "<init>") && (count == 1u || !strcmp(prototype, "(Ljava/lang/String;)V"))) {
        if (!builder && !(builder = app_attach(guest, words[0], APP_BUILDER))) return XXEMUL_STATUS_OUT_OF_MEMORY;
        builder->size = 0;
        if (count == 2u && !(part = xxemul_dex_vm_get_string(guest->vm, words[1]))) return app_throw(guest, "Ljava/lang/NullPointerException;", "StringBuilder");
        return app_append(guest, builder, part ? part : "", part ? strlen(part) : 0u);
    }
    if (!builder) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!strcmp(name, "toString")) return app_string(guest, result, builder->data, builder->size);
    if (strcmp(name, "append")) { *handled = 0; return XXEMUL_STATUS_OK; }
    if (!strncmp(prototype, "(Ljava/lang/String;)", 20)) {
        part = words[1] ? xxemul_dex_vm_get_string(guest->vm, words[1]) : "null";
        if (!part) return XXEMUL_STATUS_INVALID_ARGUMENT;
    } else if (!strncmp(prototype, "(I)", 3)) snprintf(number, sizeof(number), "%" PRId32, signed_word(words[1]));
    else if (!strncmp(prototype, "(J)", 3)) snprintf(number, sizeof(number), "%" PRId64, (int64_t)(words[1] | (uint64_t)words[2] << 32));
    else if (!strncmp(prototype, "(Z)", 3)) snprintf(number, sizeof(number), "%s", words[1] ? "true" : "false");
    else if (!strncmp(prototype, "(C)", 3)) number[app_put_unit(number, words[1] & 0xffffu)] = 0;
    else { *handled = 0; return XXEMUL_STATUS_OK; }
    if (!part) part = number;
    status = app_append(guest, builder, part, strlen(part));
    return status == XXEMUL_STATUS_OK ? app_reference(result, words[0]) : status;
}

static xxemul_status app_describe_exception(guest_machine *guest, uint32_t reference, app_object *out)
{
    const char *type = xxemul_dex_vm_object_type(guest->vm, reference), *message = xxemul_dex_vm_get_message(guest->vm, reference);
    size_t length = type ? strlen(type) : 0u;
    xxemul_status status;
    if (length < 3u) return XXEMUL_STATUS_INVALID_ARGUMENT;
    status = app_append(guest, out, type + 1, length - 2u);
    if (status != XXEMUL_STATUS_OK) return status;
    for (size_t i = 0; i < out->size; ++i) if (out->data[i] == '/') out->data[i] = '.';
    if (!message) return status;
    if ((status = app_append(guest, out, ": ", 2u)) == XXEMUL_STATUS_OK) status = app_append(guest, out, message, strlen(message));
    return status;
}

static xxemul_status app_number(guest_machine *guest, uint32_t reference, int decimal, xxemul_dex_value *result)
{
    const char *text = xxemul_dex_vm_get_string(guest->vm, reference), *p = text;
    char message[128], *end;
    if (text && decimal) {
        double value;
        while (*p && (unsigned char)*p <= ' ') ++p;
        if (*p && strspn(p, "+-0123456789.eE \t\r\n") == strlen(p)) {
            value = strtod(p, &end);
            while (*end && (unsigned char)*end <= ' ') ++end;
            if (end != p && !*end) {
                result->kind = XXEMUL_DEX_VALUE_WIDE;
                memcpy(&result->value, &value, sizeof(value));
                return XXEMUL_STATUS_OK;
            }
        }
    } else if (text) {
        int negative = *p == '-';
        int64_t value = 0;
        if (*p == '-' || *p == '+') ++p;
        if (*p) {
            while (*p >= '0' && *p <= '9' && value <= INT64_C(2147483648)) value = value * 10 + (*p++ - '0');
            if (!*p && value <= INT64_C(2147483647) + negative) return app_word(result, (uint32_t)(negative ? -value : value));
        }
    }
    snprintf(message, sizeof(message), "For input string: \"%.80s\"", text ? text : "null");
    return app_throw(guest, "Ljava/lang/NumberFormatException;", message);
}

static xxemul_status app_streams(guest_machine *guest, const char *name, const char *prototype, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_object *object = app_find(guest, words[0], APP_STREAM), *source;
    uint32_t reference = 0;
    size_t length, size;
    xxemul_status status = XXEMUL_STATUS_OK;
    if (object) {
        if (!strcmp(name, "close")) { app_release_data(guest, object); return XXEMUL_STATUS_OK; }
        if (!strcmp(name, "read") && (count == 2u || count == 4u)) {
            size_t offset = count == 4u ? words[2] : 0u;
            if ((status = xxemul_dex_vm_array_length(guest->vm, words[1], &length)) != XXEMUL_STATUS_OK) return status;
            if (count == 4u && (words[2] > length || words[3] > length - words[2])) return app_throw(guest, "Ljava/lang/IndexOutOfBoundsException;", "read");
            if (count == 4u) length = words[3];
            if (!length) return app_word(result, 0);
            size = object->size - object->position;
            if (!size) return app_word(result, UINT32_MAX);
            if (size > length) size = length;
            status = xxemul_dex_vm_write_byte_array(guest->vm, words[1], offset, (const uint8_t *)object->data + object->position, size);
            object->position += size;
            return status == XXEMUL_STATUS_OK ? app_word(result, (uint32_t)size) : status;
        }
    }
    if ((object = app_find(guest, words[0], APP_SINK))) {
        if (!strcmp(name, "size")) return app_word(result, (uint32_t)object->size);
        if (!strcmp(name, "close") || !strcmp(name, "flush")) return XXEMUL_STATUS_OK;
        if (!strcmp(name, "toByteArray")) {
            status = xxemul_dex_vm_new_byte_array(guest->vm, (const uint8_t *)object->data, object->size, &reference);
            if (status == XXEMUL_STATUS_LIMIT_REACHED) return app_throw(guest, "Ljava/lang/OutOfMemoryError;", "toByteArray");
            return status == XXEMUL_STATUS_OK ? app_reference(result, reference) : status;
        }
        if (!strcmp(name, "write") && !strcmp(prototype, "([BII)V")) {
            uint8_t *bytes;
            if ((status = xxemul_dex_vm_array_length(guest->vm, words[1], &length)) != XXEMUL_STATUS_OK) return status;
            if (words[2] > length || words[3] > length - words[2]) return app_throw(guest, "Ljava/lang/IndexOutOfBoundsException;", "write");
            if (!(bytes = malloc((size_t)words[3] + 1u))) return XXEMUL_STATUS_OUT_OF_MEMORY;
            status = xxemul_dex_vm_read_byte_array(guest->vm, words[1], words[2], bytes, words[3]);
            if (status == XXEMUL_STATUS_OK) status = app_append(guest, object, bytes, words[3]);
            free(bytes);
            return status;
        }
    }
    if ((object = app_find(guest, words[0], APP_READER))) {
        if (!strcmp(name, "close")) { app_release_data(guest, object); return XXEMUL_STATUS_OK; }
        if (!strcmp(name, "readLine")) {
            size_t start = object->position, end = start;
            char *line;
            if (start >= object->size) return app_reference(result, 0);
            while (end < object->size && object->data[end] != '\n' && object->data[end] != '\r') ++end;
            object->position = end + 1u;
            if (end + 1u < object->size && object->data[end] == '\r' && object->data[end + 1u] == '\n') ++object->position;
            if (!(line = app_decode_utf8((const uint8_t *)object->data + start, end - start))) return XXEMUL_STATUS_OUT_OF_MEMORY;
            status = app_string(guest, result, line, strlen(line));
            free(line);
            return status;
        }
    }
    if (!strcmp(name, "<init>") && !object) {
        const char *type = xxemul_dex_vm_object_type(guest->vm, words[0]);
        if (!strcmp(type, "Ljava/io/ByteArrayOutputStream;") && count == 1u) {
            object = app_attach(guest, words[0], APP_SINK);
            return object ? app_append(guest, object, "", 0u) : XXEMUL_STATUS_OUT_OF_MEMORY;
        }
        if ((!strcmp(prototype, "(Ljava/io/InputStream;Ljava/nio/charset/Charset;)V") && words[2] == guest->app->utf8) || !strcmp(prototype, "(Ljava/io/Reader;)V")) {
            /* A reader takes over the bytes of what it wraps. */
            if (!(source = app_find(guest, words[1], APP_STREAM))) source = app_find(guest, words[1], APP_READER);
            if (!source) return app_throw(guest, "Ljava/lang/NullPointerException;", "Reader");
            if (!(object = app_attach(guest, words[0], APP_READER))) return XXEMUL_STATUS_OUT_OF_MEMORY;
            object->data = source->data; object->size = source->size; object->capacity = source->capacity; object->position = source->position;
            source->data = NULL; source->size = source->capacity = source->position = 0;
            return XXEMUL_STATUS_OK;
        }
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_uri_call(guest_machine *guest, const char *name, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_object *uri = app_find(guest, words[0], APP_URI);
    const char *text = count > 1u ? xxemul_dex_vm_get_string(guest->vm, words[1]) : NULL;
    enum app_uri_kind kind;
    xxemul_status status;
    if (!strcmp(name, "getTreeDocumentId") || !strcmp(name, "getDocumentId"))
        return uri ? app_string(guest, result, uri->data, uri->size) : XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!strcmp(name, "buildChildDocumentsUriUsingTree")) kind = APP_URI_CHILDREN;
    else if (!strcmp(name, "buildDocumentUriUsingTree") || !strcmp(name, "buildDocumentUri")) kind = APP_URI_DOCUMENT;
    else if (!strcmp(name, "buildTreeDocumentUri")) kind = APP_URI_TREE;
    else { *handled = 0; return XXEMUL_STATUS_OK; }
    if (!text) return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!uri) {
        const char *authority = xxemul_dex_vm_get_string(guest->vm, words[0]);
        if (!authority) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (strcmp(authority, APP_AUTHORITY)) kind = APP_URI_FOREIGN;
    } else if (uri->value == APP_URI_FOREIGN) kind = APP_URI_FOREIGN;
    uri = app_new_uri(guest, kind, text, &status);
    return uri ? app_reference(result, uri->reference) : status;
}

static xxemul_status app_activity(guest_machine *guest, const xxemul_dex_method_info *method, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_state *app = guest->app;
    xxemul_status status;
    if ((!strcmp(method->name, "onDestroy") && count == 1u) || (!strcmp(method->name, "onActivityResult") && count == 4u)) return XXEMUL_STATUS_OK;
    if (!strcmp(method->name, "getContentResolver") && count == 1u) {
        status = app_token(guest, &app->resolver, "Landroid/content/ContentResolver;");
        return status == XXEMUL_STATUS_OK ? app_reference(result, app->resolver) : status;
    }
    if (!strcmp(method->name, "runOnUiThread") && count == 2u) {
        if (app->on_worker) return app_push(&app->posts, &app->post_count, &app->post_capacity, words[1]) ? XXEMUL_STATUS_OK : XXEMUL_STATUS_OUT_OF_MEMORY;
        xxemul_dex_value ignored;
        size_t run = xxemul_dex_vm_find_virtual_method(guest->vm, xxemul_dex_vm_object_type(guest->vm, words[1]), "run", "()V");
        return run == SIZE_MAX ? XXEMUL_STATUS_INVALID_ARGUMENT : xxemul_dex_vm_call(guest->vm, run, &words[1], 1u, &ignored);
    }
    if (!strcmp(method->name, "startActivityForResult") && count == 3u) return app_start_activity(guest, words[1], words[2]);
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static int app_starts(const char *text, const char *prefix) { return !strncmp(text, prefix, strlen(prefix)); }

static xxemul_status app_external(guest_machine *guest, const xxemul_dex_method_info *method, const uint32_t *words, size_t count, xxemul_dex_value *result, int *handled)
{
    app_state *app = guest->app;
    const char *owner = method->class_descriptor, *name = method->name, *prototype = method->prototype;
    app_object *object;
    xxemul_status status;
    *handled = 1;
    result->kind = XXEMUL_DEX_VALUE_VOID;
    if (!strcmp(owner, "Ljava/lang/StringBuilder;")) return app_builder(guest, name, prototype, words, count, result, handled);
    if (!strcmp(owner, "Ljava/lang/String;")) return app_text(guest, name, prototype, words, count, result, handled);
    if (!strcmp(owner, "Ljava/util/concurrent/atomic/AtomicInteger;")) {
        object = app_find(guest, words[0], APP_ATOMIC);
        if (!strcmp(name, "<init>")) {
            if (!object && !(object = app_attach(guest, words[0], APP_ATOMIC))) return XXEMUL_STATUS_OUT_OF_MEMORY;
            object->value = count == 2u ? signed_word(words[1]) : 0;
            return XXEMUL_STATUS_OK;
        }
        if (!object) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (!strcmp(name, "get")) return app_word(result, (uint32_t)object->value);
        if (!strcmp(name, "set")) { object->value = signed_word(words[1]); return XXEMUL_STATUS_OK; }
        if (!strcmp(name, "incrementAndGet")) { object->value = signed_word((uint32_t)object->value + 1u); return app_word(result, (uint32_t)object->value); }
    }
    if (!strcmp(owner, "Landroid/media/AudioTrack;")) return app_audio(guest, name, prototype, words, count, result, handled);
    if (!strcmp(owner, "Landroid/os/SystemClock;")) {
        if (!strcmp(name, "elapsedRealtime") || !strcmp(name, "uptimeMillis")) {
            result->kind = XXEMUL_DEX_VALUE_WIDE;
            result->value = app_now_ms();
            return XXEMUL_STATUS_OK;
        }
        if (!strcmp(name, "sleep")) {
            uint64_t bits = words[0] | (uint64_t)words[1] << 32;
            if (bits >> 63) return XXEMUL_STATUS_OK;
            if (app->on_worker) {
                app->worker.wake_ms = app_now_ms() + (bits > 86400000u ? 86400000u : bits);
                return app_pause(guest, APP_SLEEP);
            }
            xx_thread_sleep((uint32_t)(bits > 1000u ? 1000u : bits));
            return XXEMUL_STATUS_OK;
        }
    }
    if (!strcmp(owner, "Ljava/lang/Math;")) {
        int32_t a = signed_word(words[0]), b = count > 1u ? signed_word(words[1]) : 0;
        if (!strcmp(prototype, "(II)I") && !strcmp(name, "max")) return app_word(result, (uint32_t)(a > b ? a : b));
        if (!strcmp(prototype, "(II)I") && !strcmp(name, "min")) return app_word(result, (uint32_t)(a < b ? a : b));
        if (!strcmp(prototype, "(D)J") && !strcmp(name, "round")) {
            uint64_t bits = words[0] | (uint64_t)words[1] << 32;
            double value, down;
            int64_t rounded;
            memcpy(&value, &bits, sizeof(value));
            down = floor(value);
            if (value - down >= 0.5) down += 1.0;
            rounded = value != value ? 0 : down >= 9223372036854775807.0 ? INT64_MAX : down <= -9223372036854775808.0 ? INT64_MIN : (int64_t)down;
            result->kind = XXEMUL_DEX_VALUE_WIDE;
            result->value = (uint64_t)rounded;
            return XXEMUL_STATUS_OK;
        }
    }
    if (!strcmp(method->selector, "Ljava/lang/System;->arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V")) {
        size_t from, to;
        int32_t a = signed_word(words[1]), b = signed_word(words[3]), n = signed_word(words[4]);
        if ((status = xxemul_dex_vm_array_length(guest->vm, words[0], &from)) != XXEMUL_STATUS_OK ||
            (status = xxemul_dex_vm_array_length(guest->vm, words[2], &to)) != XXEMUL_STATUS_OK) return status;
        if (a < 0 || b < 0 || n < 0 || (size_t)a > from || (size_t)n > from - (size_t)a || (size_t)b > to || (size_t)n > to - (size_t)b)
            return app_throw(guest, "Ljava/lang/ArrayIndexOutOfBoundsException;", "arraycopy");
        return xxemul_dex_vm_copy_array(guest->vm, words[0], (size_t)a, words[2], (size_t)b, (size_t)n);
    }
    if (!strcmp(method->selector, "Ljava/lang/Integer;->parseInt(Ljava/lang/String;)I")) return app_number(guest, words[0], 0, result);
    if (!strcmp(method->selector, "Ljava/lang/Double;->parseDouble(Ljava/lang/String;)D")) return app_number(guest, words[0], 1, result);
    if (!strcmp(owner, "Ljava/util/Objects;") && !strcmp(name, "requireNonNull") && count == 1u)
        return words[0] ? app_reference(result, words[0]) : app_throw(guest, "Ljava/lang/NullPointerException;", "requireNonNull");
    if (!strcmp(owner, "Ljava/util/HashMap;") || !strcmp(owner, "Ljava/util/TreeMap;") || !strcmp(owner, "Ljava/util/Map;"))
        return app_map(guest, name, words, count, result, handled);
    if (!strcmp(owner, "Ljava/util/Set;") || !strcmp(owner, "Ljava/util/Iterator;")) return app_iterate(guest, name, words, result, handled);
    if (!strcmp(method->selector, "Ljava/util/concurrent/Executors;->newSingleThreadExecutor()Ljava/util/concurrent/ExecutorService;")) {
        if (app->executor) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION; /* one background thread */
        status = app_token(guest, &app->executor, "Ljava/util/concurrent/ExecutorService;");
        return status == XXEMUL_STATUS_OK ? app_reference(result, app->executor) : status;
    }
    if (app->executor && count && words[0] == app->executor) {
        if (!strcmp(name, "execute") && count == 2u) return app_execute(guest, words[1]);
        if (!strcmp(name, "shutdown")) return XXEMUL_STATUS_OK;
    }
    if (!strcmp(owner, "Landroid/content/ContentResolver;")) {
        if (!strcmp(name, "openInputStream")) return app_open_stream(guest, words[1], result);
        if (!strcmp(name, "query") && count == 6u) return app_query(guest, words, result);
    }
    if (!strcmp(owner, "Landroid/database/Cursor;")) return app_cursor(guest, name, words, count, result, handled);
    if (!strcmp(owner, "Landroid/provider/DocumentsContract;")) return app_uri_call(guest, name, words, count, result, handled);
    if (!strcmp(owner, "Landroid/content/Intent;")) {
        object = app_find(guest, words[0], APP_INTENT);
        if (!strcmp(name, "<init>") && !strcmp(prototype, "(Ljava/lang/String;)V")) {
            const char *action = xxemul_dex_vm_get_string(guest->vm, words[1]);
            if (!object && !(object = app_attach(guest, words[0], APP_INTENT))) return XXEMUL_STATUS_OUT_OF_MEMORY;
            return app_append(guest, object, action ? action : "", action ? strlen(action) : 0u);
        }
        if (!strcmp(name, "addCategory") || !strcmp(name, "setType")) return app_reference(result, words[0]);
        if (!strcmp(name, "getData")) return app_reference(result, object ? object->link : 0u);
    }
    if (app_starts(owner, "Ljava/io/") && (strstr(owner, "Reader;") || !strcmp(owner, "Ljava/io/InputStream;") || !strcmp(owner, "Ljava/io/ByteArrayOutputStream;")))
        return app_streams(guest, name, prototype, words, count, result, handled);
    if (count && words[0] && !(method->access_flags & DEX_ACC_STATIC)) {
        int matches = 0;
        const char *type = xxemul_dex_vm_object_type(guest->vm, words[0]);
        if (type && (!strcmp(type, "Ljava/lang/Throwable;") || app_relationship(type, "Ljava/lang/Throwable;") == 1)) {
            if (!strcmp(name, "<init>")) {
                const char *message = count > 1u && app_starts(prototype, "(Ljava/lang/String;") ? xxemul_dex_vm_get_string(guest->vm, words[1]) : NULL;
                return message ? xxemul_dex_vm_set_message(guest->vm, words[0], message) : XXEMUL_STATUS_OK;
            }
            if (!strcmp(name, "addSuppressed")) return XXEMUL_STATUS_OK;
            if (!strcmp(name, "getMessage")) {
                const char *message = xxemul_dex_vm_get_message(guest->vm, words[0]);
                return message ? app_string(guest, result, message, strlen(message)) : app_reference(result, 0);
            }
            if (!strcmp(name, "toString")) {
                app_object text = {0};
                status = app_describe_exception(guest, words[0], &text);
                if (status == XXEMUL_STATUS_OK) status = app_string(guest, result, text.data, text.size);
                app_release_data(guest, &text);
                return status;
            }
        }
        if (guest->activity && words[0] == guest->activity && !method->code_units) {
            status = xxemul_dex_vm_is_instance(guest->vm, words[0], ACTIVITY, &matches);
            if (status == XXEMUL_STATUS_OK && matches) return app_activity(guest, method, words, count, result, handled);
        }
        /* try-with-resources closes through the interface */
        if (!strcmp(name, "close") && count == 1u)
            return app_find(guest, words[0], APP_CURSOR) ? XXEMUL_STATUS_OK : app_streams(guest, name, prototype, words, count, result, handled);
    }
    if (!strcmp(owner, "Landroid/util/Log;") && !strcmp(prototype, "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/Throwable;)I")) {
        app_object text = {0};
        status = android_log(guest, guest->vm, method, words, result);
        if (status == XXEMUL_STATUS_OK && words[2] && (status = app_describe_exception(guest, words[2], &text)) == XXEMUL_STATUS_OK) {
            write_string(guest, 2, text.data);
            write_bytes(guest, 2, "\n", 1);
        }
        app_release_data(guest, &text);
        return status;
    }
    *handled = 0;
    return XXEMUL_STATUS_OK;
}

static xxemul_status app_static_field(guest_machine *guest, const char *owner, const char *name, uint64_t *value)
{
    app_state *app = guest->app;
    uint32_t *slot;
    const char *type;
    if (!strcmp(owner, "Ljava/lang/String;") && !strcmp(name, "CASE_INSENSITIVE_ORDER")) { slot = &app->ignore_case; type = "Ljava/util/Comparator;"; }
    else if (!strcmp(owner, "Ljava/nio/charset/StandardCharsets;") && !strcmp(name, "UTF_8")) { slot = &app->utf8; type = "Ljava/nio/charset/Charset;"; }
    else if (!strcmp(owner, "Ljava/util/Locale;") && !strcmp(name, "ROOT")) { slot = &app->root_locale; type = "Ljava/util/Locale;"; }
    else return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    xxemul_status status = app_token(guest, slot, type);
    *value = *slot;
    return status;
}

/* Run what is due: the queue of the UI thread, then the background thread for
 * one slice of host time. Returns 1 while the background thread has work. */
static int app_run(guest_machine *guest, uint64_t *executed)
{
    app_state *app = guest->app;
    uint64_t start = app_now_ms(), now = start, before = app->worker.instructions;
    int busy = 0;
    app->ui_slices = 0;
    do {
        app_audio_clock(app, now);
        while (app->post_first < app->post_count && guest->state != GUEST_FAILED) {
            uint32_t task = app->posts[app->post_first++];
            (void)android_notify(guest, task, "run", "()V", NULL, 0u);
            if (executed) ++*executed; /* the display may have changed */
        }
        app->post_first = app->post_count = 0;
        if (guest->state == GUEST_FAILED || guest->state == GUEST_EXITED) return 0;
        busy = app_worker_ready(&app->worker, now);
        if (busy) app_worker_step(guest);
        now = app_now_ms();
    } while (busy && now - start < APP_SLICE_MS);
    if (executed) *executed += app->worker.instructions - before;
    return busy || app->post_count;
}

/* Nothing queued and nothing left to finish. */
static int app_idle(const guest_machine *guest)
{
    const app_worker *worker = &guest->app->worker;
    return !guest->app->post_count && (!worker->thread || worker->finished || (worker->wait == APP_IDLE && worker->first == worker->count));
}
