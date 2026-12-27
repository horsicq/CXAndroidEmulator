/* Bionic services for AArch64 libraries. One guest thread, no host files:
 * file calls fail as on an empty file system, and thread creation is refused. */
#include "native_libc.h"
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LIBC_KEYS 128u
#define LIBC_ONCE 16u
#define LIBC_CLASSES 128u
#define LIBC_TEXT_LIMIT (64u * 1024u * 1024u)
#define HEAP_MAGIC UINT64_C(0x5841504b48500000)

/* Bionic errno values. */
enum { B_EPERM = 1, B_ENOENT = 2, B_EAGAIN = 11, B_EACCES = 13, B_EINVAL = 22, B_ERANGE = 34, B_ENOSYS = 38, B_EILSEQ = 84, B_ETIMEDOUT = 110, B_ENOMEM = 12 };

/* Offsets in the data block. */
enum { D_ERRNO = 0, D_ONCE = 0x40, D_THREAD = 0x200, D_LCONV = 0x400, D_C = 0x500, D_POINT = 0x508, D_EMPTY = 0x510, D_LOCALE = 0x520, D_PHDR = 0x600, D_STUB = 0x700 };

typedef struct free_list {
    uint64_t *blocks;
    size_t count, capacity;
} free_list;

struct native_libc {
    xapkemul_host_output output;
    uint64_t load_bias, data, files, heap, heap_size, heap_used;
    free_list lists[LIBC_CLASSES];
    uint64_t keys[LIBC_KEYS];
    unsigned key_count;
    uint64_t once_return[LIBC_ONCE];
    unsigned once_depth;
    char line[1024]; /* pending stdout/stderr text */
    size_t line_size;
    int line_stream;
};

typedef struct libc_call {
    native_libc *libc;
    xxemul *cpu;
    xxemul_arm_state s;
    const char *name;
    int jumped; /* the handler chose the next pc */
} libc_call;
typedef xxemul_status (*libc_handler)(libc_call *c);

#define A(n) (c->s.gpr[n])
#define TRY(expression)                                      \
    do {                                                     \
        xxemul_status try_status = (expression);             \
        if (try_status != XXEMUL_STATUS_OK) return try_status; \
    } while (0)

/* ---- guest memory -------------------------------------------------------- */
static xxemul_status get(libc_call *c, uint64_t at, void *to, size_t size)
{
    return size ? xxemul_read_memory(c->cpu, at, to, size) : XXEMUL_STATUS_OK;
}
static xxemul_status put(libc_call *c, uint64_t at, const void *from, size_t size)
{
    return size ? xxemul_write_memory(c->cpu, at, from, size) : XXEMUL_STATUS_OK;
}
static xxemul_status put64(libc_call *c, uint64_t at, uint64_t value)
{
    uint8_t b[8];
    unsigned i;
    for (i = 0; i < 8; ++i) b[i] = (uint8_t)(value >> (i * 8));
    return put(c, at, b, 8);
}
static xxemul_status put32(libc_call *c, uint64_t at, uint32_t value)
{
    uint8_t b[4];
    unsigned i;
    for (i = 0; i < 4; ++i) b[i] = (uint8_t)(value >> (i * 8));
    return put(c, at, b, 4);
}
static xxemul_status get64(libc_call *c, uint64_t at, uint64_t *value)
{
    uint8_t b[8];
    unsigned i;
    TRY(get(c, at, b, 8));
    *value = 0;
    for (i = 0; i < 8; ++i) *value |= (uint64_t)b[i] << (i * 8);
    return XXEMUL_STATUS_OK;
}
static xxemul_status get32(libc_call *c, uint64_t at, uint32_t *value)
{
    uint8_t b[4];
    TRY(get(c, at, b, 4));
    *value = b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return XXEMUL_STATUS_OK;
}
/* Length of a guest string, at most limit. Never reads past a 256-byte line
 * that holds no part of the string, so a string may end at the arena's end. */
static xxemul_status text_length(libc_call *c, uint64_t at, uint64_t limit, uint64_t *length)
{
    uint8_t b[256];
    uint64_t n = 0;
    while (n < limit) {
        size_t chunk = 256u - (size_t)((at + n) & 255u);
        const uint8_t *end;
        if (chunk > limit - n) chunk = (size_t)(limit - n);
        TRY(get(c, at + n, b, chunk));
        end = (const uint8_t *)memchr(b, 0, chunk);
        if (end) {
            *length = n + (uint64_t)(end - b);
            return XXEMUL_STATUS_OK;
        }
        n += chunk;
        if (n > LIBC_TEXT_LIMIT) return XXEMUL_STATUS_LIMIT_REACHED;
    }
    *length = limit;
    return XXEMUL_STATUS_OK;
}
/* Host copy of a guest string; the caller frees it. */
static xxemul_status text(libc_call *c, uint64_t at, char **out)
{
    uint64_t length;
    xxemul_status status;
    *out = NULL;
    TRY(text_length(c, at, UINT64_MAX, &length));
    *out = (char *)malloc((size_t)length + 1);
    if (!*out) return XXEMUL_STATUS_OUT_OF_MEMORY;
    status = get(c, at, *out, (size_t)length);
    (*out)[length] = 0;
    if (status != XXEMUL_STATUS_OK) {
        free(*out);
        *out = NULL;
    }
    return status;
}
static xxemul_status fail_errno(libc_call *c, int error, uint64_t result)
{
    A(0) = result;
    return put32(c, c->libc->data + D_ERRNO, (uint32_t)error);
}

/* ---- floating point ------------------------------------------------------ */
static double d_arg(const libc_call *c, unsigned n)
{
    double v;
    memcpy(&v, c->s.v[n], 8);
    return v;
}
static float f_arg(const libc_call *c, unsigned n)
{
    float v;
    memcpy(&v, c->s.v[n], 4);
    return v;
}
static void d_result(libc_call *c, double v)
{
    memset(c->s.v[0], 0, 16);
    memcpy(c->s.v[0], &v, 8);
}
static void f_result(libc_call *c, float v)
{
    memset(c->s.v[0], 0, 16);
    memcpy(c->s.v[0], &v, 4);
}
/* Long double is IEEE binary128 in the guest. */
static double quad_to_double(const uint8_t bytes[16])
{
    uint64_t low = 0, high = 0, top;
    unsigned i, exponent;
    double v;
    for (i = 0; i < 8; ++i) {
        low |= (uint64_t)bytes[i] << (i * 8);
        high |= (uint64_t)bytes[8 + i] << (i * 8);
    }
    exponent = (unsigned)(high >> 48) & 0x7fffu;
    top = high & UINT64_C(0xffffffffffff);
    if (exponent == 0x7fffu) v = (top | low) ? (double)NAN : (double)INFINITY;
    else if (!exponent) v = 0.0; /* below the double range */
    else {
        top = (top | UINT64_C(0x1000000000000)) << 15 | low >> 49;
        if (low & UINT64_C(0x1ffffffffffff)) top |= 1u;
        v = ldexp((double)top, (int)exponent - 16383 - 63);
    }
    return high >> 63 ? -v : v;
}
static void double_to_quad(double v, uint8_t bytes[16])
{
    uint64_t low = 0, high = 0, mantissa;
    unsigned i;
    int exponent;
    if (isnan(v)) high = UINT64_C(0x7fff800000000000);
    else if (isinf(v)) high = UINT64_C(0x7fff000000000000);
    else if (v != 0.0) {
        mantissa = (uint64_t)ldexp(frexp(fabs(v), &exponent), 53) & UINT64_C(0xfffffffffffff);
        high = (uint64_t)(exponent - 1 + 16383) << 48 | mantissa >> 4;
        low = mantissa << 60;
    }
    if (signbit(v)) high |= UINT64_C(0x8000000000000000);
    for (i = 0; i < 8; ++i) {
        bytes[i] = (uint8_t)(low >> (i * 8));
        bytes[8 + i] = (uint8_t)(high >> (i * 8));
    }
}
#define MATH(name, expression)                  \
    static xxemul_status do_##name(libc_call *c) \
    {                                           \
        double x = d_arg(c, 0);                 \
        d_result(c, expression);                \
        return XXEMUL_STATUS_OK;                \
    }
MATH(sin, sin(x))
MATH(cos, cos(x))
MATH(tan, tan(x))
MATH(tanh, tanh(x))
MATH(exp, exp(x))
MATH(exp2, exp2(x))
MATH(log2, log2(x))
MATH(log1p, log1p(x))
MATH(pow, pow(x, d_arg(c, 1)))
MATH(fmod, fmod(x, d_arg(c, 1)))
static xxemul_status do_expf(libc_call *c)
{
    f_result(c, expf(f_arg(c, 0)));
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_sincos(libc_call *c)
{
    double x = d_arg(c, 0), s = sin(x), k = cos(x);
    TRY(put(c, A(0), &s, 8));
    return put(c, A(1), &k, 8);
}
static xxemul_status do_sincosl(libc_call *c)
{
    double x = quad_to_double(c->s.v[0]);
    uint8_t q[16];
    double_to_quad(sin(x), q);
    TRY(put(c, A(0), q, 16));
    double_to_quad(cos(x), q);
    return put(c, A(1), q, 16);
}
static xxemul_status do_sqrtl(libc_call *c)
{
    double_to_quad(sqrt(quad_to_double(c->s.v[0])), c->s.v[0]);
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_powl(libc_call *c)
{
    double_to_quad(pow(quad_to_double(c->s.v[0]), quad_to_double(c->s.v[1])), c->s.v[0]);
    return XXEMUL_STATUS_OK;
}

/* ---- heap ---------------------------------------------------------------- *
 * Size classes: 16-byte steps to 1 KiB, then four steps per power of two. A
 * 16-byte header before each block holds its class and the block's start. */
static size_t class_size(unsigned index)
{
    unsigned group;
    if (index < 64) return ((size_t)index + 1) * 16;
    index -= 64;
    group = index / 4;
    return ((size_t)1024 << group) / 4 * (index % 4 + 5);
}
static unsigned size_class(uint64_t size)
{
    unsigned index = 64;
    if (size <= 1024) return size ? (unsigned)((size - 1) / 16) : 0;
    while (index < LIBC_CLASSES && class_size(index) < size) ++index;
    return index;
}
static xxemul_status heap_take(libc_call *c, uint64_t size, uint64_t *result)
{
    native_libc *l = c->libc;
    unsigned index;
    uint64_t block, total;
    *result = 0;
    if (size > l->heap_size) return XXEMUL_STATUS_OK;
    index = size_class(size);
    if (index >= LIBC_CLASSES) return XXEMUL_STATUS_OK;
    if (l->lists[index].count) block = l->lists[index].blocks[--l->lists[index].count];
    else {
        total = class_size(index) + 16;
        if (total > l->heap_size - l->heap_used) return XXEMUL_STATUS_OK;
        block = l->heap + l->heap_used;
        l->heap_used += total;
    }
    TRY(put64(c, block, HEAP_MAGIC | index));
    TRY(put64(c, block + 8, block));
    *result = block + 16;
    return XXEMUL_STATUS_OK;
}
static xxemul_status heap_block(libc_call *c, uint64_t at, unsigned *index, uint64_t *block)
{
    uint64_t header;
    if (at < c->libc->heap + 16 || at >= c->libc->heap + c->libc->heap_used || (at & 15)) return XXEMUL_STATUS_ADDRESS_FAULT;
    TRY(get64(c, at - 16, &header));
    TRY(get64(c, at - 8, block));
    if ((header & ~UINT64_C(0xff)) != HEAP_MAGIC || (header & 0xff) >= LIBC_CLASSES || *block > at - 16 || *block < c->libc->heap) {
        xapkemul_host_log(&c->libc->output, 2, "[native libc] %s: 0x%" PRIx64 " is not an allocated block\n", c->name, at);
        return XXEMUL_STATUS_ADDRESS_FAULT;
    }
    *index = (unsigned)(header & 0xff);
    return XXEMUL_STATUS_OK;
}
static xxemul_status heap_give(libc_call *c, uint64_t at)
{
    free_list *list;
    unsigned index;
    uint64_t block;
    if (!at) return XXEMUL_STATUS_OK;
    TRY(heap_block(c, at, &index, &block));
    list = &c->libc->lists[index];
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 32;
        uint64_t *blocks = (uint64_t *)realloc(list->blocks, capacity * sizeof(*blocks));
        if (!blocks) return XXEMUL_STATUS_OUT_OF_MEMORY;
        list->blocks = blocks;
        list->capacity = capacity;
    }
    list->blocks[list->count++] = block;
    return put64(c, at - 16, 0); /* a second free is reported */
}
static xxemul_status fill(libc_call *c, uint64_t at, int byte, uint64_t size)
{
    uint8_t b[4096];
    memset(b, byte, size < sizeof(b) ? (size_t)size : sizeof(b));
    while (size) {
        size_t chunk = size < sizeof(b) ? (size_t)size : sizeof(b);
        TRY(put(c, at, b, chunk));
        at += chunk;
        size -= chunk;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status copy(libc_call *c, uint64_t to, uint64_t from, uint64_t size)
{
    uint8_t b[4096];
    int backwards = to > from && to - from < size;
    uint64_t done = 0;
    while (done < size) {
        size_t chunk = size - done < sizeof(b) ? (size_t)(size - done) : sizeof(b);
        uint64_t offset = backwards ? size - done - chunk : done;
        TRY(get(c, from + offset, b, chunk));
        TRY(put(c, to + offset, b, chunk));
        done += chunk;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status allocated(libc_call *c, uint64_t size, uint64_t *result)
{
    TRY(heap_take(c, size, result));
    return *result ? XXEMUL_STATUS_OK : put32(c, c->libc->data + D_ERRNO, B_ENOMEM);
}
static xxemul_status do_malloc(libc_call *c)
{
    return allocated(c, A(0), &A(0));
}
static xxemul_status do_calloc(libc_call *c)
{
    uint64_t size = A(0) * A(1);
    if (A(0) && size / A(0) != A(1)) return fail_errno(c, B_ENOMEM, 0);
    TRY(allocated(c, size, &A(0)));
    return A(0) ? fill(c, A(0), 0, size) : XXEMUL_STATUS_OK;
}
static xxemul_status do_free(libc_call *c)
{
    return heap_give(c, A(0));
}
static xxemul_status do_realloc(libc_call *c)
{
    uint64_t old = A(0), size = A(1), block, result, room;
    unsigned index;
    if (!old) return allocated(c, size, &A(0));
    if (!size) {
        A(0) = 0;
        return heap_give(c, old);
    }
    TRY(heap_block(c, old, &index, &block));
    room = class_size(index) - (old - 16 - block);
    if (size <= room) return XXEMUL_STATUS_OK;
    TRY(allocated(c, size, &result));
    if (result) {
        TRY(copy(c, result, old, room));
        TRY(heap_give(c, old));
    }
    A(0) = result;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_posix_memalign(libc_call *c)
{
    uint64_t to = A(0), alignment = A(1), block, at;
    unsigned index;
    if (alignment < 8 || (alignment & (alignment - 1)) || alignment > c->libc->heap_size) {
        A(0) = B_EINVAL;
        return XXEMUL_STATUS_OK;
    }
    TRY(heap_take(c, alignment > 16 ? A(2) + alignment : A(2), &block));
    A(0) = block ? 0 : B_ENOMEM;
    if (!block) return XXEMUL_STATUS_OK;
    at = (block + alignment - 1) & ~(alignment - 1);
    if (at != block) {
        uint64_t start;
        TRY(heap_block(c, block, &index, &start));
        TRY(put64(c, at - 16, HEAP_MAGIC | index));
        TRY(put64(c, at - 8, start));
    }
    return put64(c, to, at);
}

/* ---- memory and strings -------------------------------------------------- */
static xxemul_status do_memcpy(libc_call *c)
{
    return copy(c, A(0), A(1), A(2));
}
static xxemul_status do_memcpy_chk(libc_call *c)
{
    return A(2) > A(3) ? XXEMUL_STATUS_ADDRESS_FAULT : copy(c, A(0), A(1), A(2));
}
static xxemul_status do_memset(libc_call *c)
{
    return fill(c, A(0), (int)(uint8_t)A(1), A(2));
}
static xxemul_status do_memchr(libc_call *c)
{
    uint8_t b[256];
    uint64_t n = 0;
    while (n < A(2)) {
        size_t chunk = 256u - (size_t)((A(0) + n) & 255u);
        const uint8_t *found;
        if (chunk > A(2) - n) chunk = (size_t)(A(2) - n);
        TRY(get(c, A(0) + n, b, chunk));
        found = (const uint8_t *)memchr(b, (int)(uint8_t)A(1), chunk);
        if (found) {
            A(0) += n + (uint64_t)(found - b);
            return XXEMUL_STATUS_OK;
        }
        n += chunk;
    }
    A(0) = 0;
    return XXEMUL_STATUS_OK;
}
/* strings: stop at NUL. fold: ASCII case-insensitive. */
static xxemul_status compare(libc_call *c, uint64_t limit, int strings, int fold)
{
    uint8_t l[256], r[256];
    uint64_t n = 0, left = A(0), right = A(1);
    A(0) = 0;
    while (n < limit) {
        size_t chunk = 256u - (size_t)((left + n) & 255u), other = 256u - (size_t)((right + n) & 255u), i;
        if (other < chunk) chunk = other;
        if (chunk > limit - n) chunk = (size_t)(limit - n);
        TRY(get(c, left + n, l, chunk));
        TRY(get(c, right + n, r, chunk));
        for (i = 0; i < chunk; ++i) {
            int x = l[i], y = r[i];
            if (fold) {
                if (x >= 'A' && x <= 'Z') x += 32;
                if (y >= 'A' && y <= 'Z') y += 32;
            }
            if (x != y) {
                A(0) = (uint32_t)(x - y);
                return XXEMUL_STATUS_OK;
            }
            if (strings && !x) return XXEMUL_STATUS_OK;
        }
        n += chunk;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_memcmp(libc_call *c) { return compare(c, A(2), 0, 0); }
static xxemul_status do_strcmp(libc_call *c) { return compare(c, UINT64_MAX, 1, 0); }
static xxemul_status do_strncmp(libc_call *c) { return compare(c, A(2), 1, 0); }
static xxemul_status do_strcasecmp(libc_call *c) { return compare(c, UINT64_MAX, 1, 1); }
static xxemul_status do_strlen(libc_call *c) { return text_length(c, A(0), UINT64_MAX, &A(0)); }
static xxemul_status do_strxfrm(libc_call *c)
{
    uint64_t length;
    TRY(text_length(c, A(1), UINT64_MAX, &length));
    if (length < A(2)) TRY(copy(c, A(0), A(1), length + 1));
    A(0) = length;
    return XXEMUL_STATUS_OK;
}
enum number_kind { N_LONG, N_ULONG, N_DOUBLE, N_FLOAT, N_QUAD };
static xxemul_status to_number(libc_call *c, enum number_kind kind)
{
    char *s, *end;
    uint64_t at = A(0), to = A(1), value = 0;
    double number = 0.0;
    TRY(text(c, at, &s));
    errno = 0;
    if (kind == N_LONG) value = (uint64_t)strtoll(s, &end, (int)(int32_t)A(2));
    else if (kind == N_ULONG) value = strtoull(s, &end, (int)(int32_t)A(2));
    else number = strtod(s, &end);
    at += (uint64_t)(end - s);
    free(s);
    if (kind == N_DOUBLE) d_result(c, number);
    else if (kind == N_FLOAT) f_result(c, (float)number);
    else if (kind == N_QUAD) double_to_quad(number, c->s.v[0]);
    else A(0) = value;
    if (errno == ERANGE) TRY(put32(c, c->libc->data + D_ERRNO, B_ERANGE));
    return to ? put64(c, to, at) : XXEMUL_STATUS_OK;
}
static xxemul_status do_strtol(libc_call *c) { return to_number(c, N_LONG); }
static xxemul_status do_strtoul(libc_call *c) { return to_number(c, N_ULONG); }
static xxemul_status do_strtod(libc_call *c) { return to_number(c, N_DOUBLE); }
static xxemul_status do_strtof(libc_call *c) { return to_number(c, N_FLOAT); }
static xxemul_status do_strtold(libc_call *c) { return to_number(c, N_QUAD); }

/* ---- wide characters: UTF-8 and 32-bit wchar_t ---------------------------- */
static int utf8_decode(const uint8_t *s, size_t size, uint32_t *value)
{ /* length, 0 for a truncated sequence, -1 for an invalid one */
    unsigned need, i;
    uint32_t v;
    if (!size) return 0;
    if (s[0] < 0x80) {
        *value = s[0];
        return 1;
    }
    if (s[0] >= 0xc2 && s[0] <= 0xdf) need = 2, v = s[0] & 31u;
    else if ((s[0] & 0xf0) == 0xe0) need = 3, v = s[0] & 15u;
    else if (s[0] >= 0xf0 && s[0] <= 0xf4) need = 4, v = s[0] & 7u;
    else return -1;
    for (i = 1; i < need; ++i) {
        if (i == size) return 0;
        if ((s[i] & 0xc0) != 0x80) return -1;
        v = v << 6 | (s[i] & 63u);
    }
    if ((need == 3 && v < 0x800) || (need == 4 && (v < 0x10000 || v > 0x10ffff)) || (v >= 0xd800 && v <= 0xdfff)) return -1;
    *value = v;
    return (int)need;
}
static unsigned utf8_encode(uint32_t v, uint8_t s[4])
{
    if (v < 0x80) {
        s[0] = (uint8_t)v;
        return 1;
    }
    if (v < 0x800) {
        s[0] = (uint8_t)(0xc0 | v >> 6);
        s[1] = (uint8_t)(0x80 | (v & 63));
        return 2;
    }
    if (v >= 0xd800 && v <= 0xdfff) return 0;
    if (v < 0x10000) {
        s[0] = (uint8_t)(0xe0 | v >> 12);
        s[1] = (uint8_t)(0x80 | (v >> 6 & 63));
        s[2] = (uint8_t)(0x80 | (v & 63));
        return 3;
    }
    if (v > 0x10ffff) return 0;
    s[0] = (uint8_t)(0xf0 | v >> 18);
    s[1] = (uint8_t)(0x80 | (v >> 12 & 63));
    s[2] = (uint8_t)(0x80 | (v >> 6 & 63));
    s[3] = (uint8_t)(0x80 | (v & 63));
    return 4;
}
static xxemul_status decode_one(libc_call *c, uint64_t to, uint64_t from, uint64_t size)
{
    uint8_t b[4];
    size_t have = 0;
    uint32_t v = 0;
    int length = 0;
    if (!from) {
        A(0) = 0;
        return XXEMUL_STATUS_OK;
    }
    while (have < 4 && have < size && !length) {
        TRY(get(c, from + have, b + have, 1));
        ++have;
        length = utf8_decode(b, have, &v);
    }
    if (length < 0) return fail_errno(c, B_EILSEQ, UINT64_MAX);
    if (!length) {
        A(0) = UINT64_MAX - 1; /* incomplete */
        return XXEMUL_STATUS_OK;
    }
    if (to) TRY(put32(c, to, v));
    A(0) = v ? (uint64_t)length : 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_mbrtowc(libc_call *c) { return decode_one(c, A(0), A(1), A(2)); }
static xxemul_status do_mbrlen(libc_call *c) { return decode_one(c, 0, A(0), A(1)); }
static xxemul_status do_mbtowc(libc_call *c)
{
    TRY(decode_one(c, A(0), A(1), A(2)));
    if (A(0) >= UINT64_MAX - 1) A(0) = UINT32_MAX;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_wcrtomb(libc_call *c)
{
    uint8_t b[4];
    unsigned n;
    if (!A(0)) {
        A(0) = 1;
        return XXEMUL_STATUS_OK;
    }
    n = utf8_encode((uint32_t)A(1), b);
    if (!n) return fail_errno(c, B_EILSEQ, UINT64_MAX);
    TRY(put(c, A(0), b, n));
    A(0) = n;
    return XXEMUL_STATUS_OK;
}
static xxemul_status narrow_to_wide(libc_call *c, uint64_t to, uint64_t source, uint64_t bytes, uint64_t room)
{
    uint64_t from, n = 0;
    TRY(get64(c, source, &from));
    while (!to || n < room) {
        uint32_t v;
        TRY(decode_one(c, 0, from, bytes));
        if (A(0) == UINT64_MAX) return XXEMUL_STATUS_OK;
        if (A(0) == UINT64_MAX - 1) break; /* the input ends here */
        if (!A(0)) {
            if (to) TRY(put32(c, to + n * 4, 0));
            from = 0;
            break;
        }
        {
            uint8_t b[4] = {0};
            TRY(get(c, from, b, (size_t)A(0)));
            (void)utf8_decode(b, 4, &v);
        }
        if (to) TRY(put32(c, to + n * 4, v));
        from += A(0);
        bytes -= A(0);
        ++n;
    }
    A(0) = n;
    return to ? put64(c, source, from) : XXEMUL_STATUS_OK;
}
static xxemul_status do_mbsrtowcs(libc_call *c) { return narrow_to_wide(c, A(0), A(1), UINT64_MAX, A(2)); }
static xxemul_status do_mbsnrtowcs(libc_call *c) { return narrow_to_wide(c, A(0), A(1), A(2), A(3)); }
static xxemul_status do_wcsnrtombs(libc_call *c)
{
    uint64_t to = A(0), source = A(1), count = A(2), room = A(3), from, n = 0;
    TRY(get64(c, source, &from));
    for (; count; --count, from += 4) {
        uint8_t b[4];
        uint32_t v;
        unsigned size;
        TRY(get32(c, from, &v));
        size = utf8_encode(v, b);
        if (!size) return fail_errno(c, B_EILSEQ, UINT64_MAX);
        if (to && size > room - n) break;
        if (to) TRY(put(c, to + n, b, size));
        if (!v) {
            from = 0;
            break;
        }
        n += size;
    }
    A(0) = n;
    return to ? put64(c, source, from) : XXEMUL_STATUS_OK;
}
static xxemul_status do_wide_ascii(libc_call *c) /* btowc, wctob */
{
    A(0) = (uint32_t)A(0) < 0x80 ? (uint32_t)A(0) : UINT32_MAX;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_wcslen(libc_call *c)
{
    uint64_t n = 0;
    uint32_t v;
    for (;; ++n) {
        TRY(get32(c, A(0) + n * 4, &v));
        if (!v) break;
    }
    A(0) = n;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_wmemchr(libc_call *c)
{
    uint64_t n;
    uint32_t v;
    for (n = 0; n < A(2); ++n) {
        TRY(get32(c, A(0) + n * 4, &v));
        if (v == (uint32_t)A(1)) {
            A(0) += n * 4;
            return XXEMUL_STATUS_OK;
        }
    }
    A(0) = 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status wide_compare(libc_call *c, uint64_t limit, int strings)
{
    uint64_t n, left = A(0), right = A(1);
    A(0) = 0;
    for (n = 0; n < limit; ++n) {
        uint32_t x, y;
        TRY(get32(c, left + n * 4, &x));
        TRY(get32(c, right + n * 4, &y));
        if (x != y) {
            A(0) = (int32_t)x < (int32_t)y ? UINT32_MAX : 1u;
            break;
        }
        if (strings && !x) break;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_wmemcmp(libc_call *c) { return wide_compare(c, A(2), 0); }
static xxemul_status do_wcscoll(libc_call *c) { return wide_compare(c, UINT64_MAX, 1); }
/* ASCII classification, as in the C locale. */
#define WIDE_CLASS(name, expression)            \
    static xxemul_status do_##name(libc_call *c) \
    {                                           \
        uint32_t v = (uint32_t)A(0);            \
        A(0) = v < 128 && (expression);         \
        return XXEMUL_STATUS_OK;                \
    }
#define IS_UPPER (v >= 'A' && v <= 'Z')
#define IS_LOWER (v >= 'a' && v <= 'z')
#define IS_DIGIT (v >= '0' && v <= '9')
WIDE_CLASS(iswalpha, IS_UPPER || IS_LOWER)
WIDE_CLASS(iswblank, v == ' ' || v == '\t')
WIDE_CLASS(iswcntrl, v < 32 || v == 127)
WIDE_CLASS(iswdigit, IS_DIGIT)
WIDE_CLASS(iswlower, IS_LOWER)
WIDE_CLASS(iswprint, v >= 32 && v < 127)
WIDE_CLASS(iswpunct, v > 32 && v < 127 && !IS_UPPER && !IS_LOWER && !IS_DIGIT)
WIDE_CLASS(iswspace, v == ' ' || (v >= 9 && v <= 13))
WIDE_CLASS(iswupper, IS_UPPER)
WIDE_CLASS(iswxdigit, IS_DIGIT || (v >= 'a' && v <= 'f') || (v >= 'A' && v <= 'F'))
static xxemul_status do_towlower(libc_call *c)
{
    uint32_t v = (uint32_t)A(0);
    A(0) = IS_UPPER ? v + 32 : v;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_towupper(libc_call *c)
{
    uint32_t v = (uint32_t)A(0);
    A(0) = IS_LOWER ? v - 32 : v;
    return XXEMUL_STATUS_OK;
}

/* ---- variable arguments --------------------------------------------------- *
 * Both a call's own registers and an AAPCS64 va_list are read through this. */
typedef struct arguments {
    uint64_t stack, gr_top, vr_top;
    int32_t gr_offset, vr_offset;
    unsigned gr, vr; /* next register of a direct call, 8 when used up */
    int list;
} arguments;
static void direct_arguments(const libc_call *c, unsigned fixed, arguments *a)
{
    memset(a, 0, sizeof(*a));
    a->stack = c->s.sp;
    a->gr = fixed;
}
static xxemul_status list_arguments(libc_call *c, uint64_t at, arguments *a)
{
    uint32_t offset;
    memset(a, 0, sizeof(*a));
    a->list = 1;
    TRY(get64(c, at, &a->stack));
    TRY(get64(c, at + 8, &a->gr_top));
    TRY(get64(c, at + 16, &a->vr_top));
    TRY(get32(c, at + 24, &offset));
    a->gr_offset = (int32_t)offset;
    TRY(get32(c, at + 28, &offset));
    a->vr_offset = (int32_t)offset;
    return XXEMUL_STATUS_OK;
}
static xxemul_status next_integer(libc_call *c, arguments *a, uint64_t *value)
{
    if (a->list && a->gr_offset < 0) {
        TRY(get64(c, a->gr_top + (uint64_t)(int64_t)a->gr_offset, value));
        a->gr_offset += 8;
        return XXEMUL_STATUS_OK;
    }
    if (!a->list && a->gr < 8) {
        *value = A(a->gr++);
        return XXEMUL_STATUS_OK;
    }
    TRY(get64(c, a->stack, value));
    a->stack += 8;
    return XXEMUL_STATUS_OK;
}
static xxemul_status next_double(libc_call *c, arguments *a, int quad, double *value)
{
    uint8_t b[16] = {0};
    if (a->list && a->vr_offset < 0) {
        TRY(get(c, a->vr_top + (uint64_t)(int64_t)a->vr_offset, b, 16));
        a->vr_offset += 16;
    } else if (!a->list && a->vr < 8) memcpy(b, c->s.v[a->vr++], 16);
    else {
        if (quad) a->stack = (a->stack + 15) & ~UINT64_C(15);
        TRY(get(c, a->stack, b, quad ? 16 : 8));
        a->stack += quad ? 16 : 8;
    }
    if (quad) *value = quad_to_double(b);
    else memcpy(value, b, 8);
    return XXEMUL_STATUS_OK;
}

/* ---- formatted output ----------------------------------------------------- */
typedef struct buffer {
    char *data;
    size_t size, capacity;
} buffer;
static xxemul_status append(buffer *b, const char *data, size_t size)
{
    if (size >= b->capacity - b->size) {
        size_t capacity = (b->size + size + 1) * 2;
        char *grown;
        if (capacity > LIBC_TEXT_LIMIT) return XXEMUL_STATUS_LIMIT_REACHED;
        grown = (char *)realloc(b->data, capacity);
        if (!grown) return XXEMUL_STATUS_OUT_OF_MEMORY;
        b->data = grown;
        b->capacity = capacity;
    }
    if (size) memcpy(b->data + b->size, data, size);
    b->size += size;
    b->data[b->size] = 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status pad(buffer *b, char byte, int64_t count)
{
    while (count-- > 0) TRY(append(b, &byte, 1));
    return XXEMUL_STATUS_OK;
}
static xxemul_status format_text(libc_call *c, const char *f, arguments *a, buffer *b)
{
    TRY(append(b, "", 0));
    while (*f) {
        const char *plain = f;
        char flags[8], spec[32], small[512];
        size_t flag_count = 0;
        int width = 0, precision = -1, length = 0, left = 0, written;
        uint64_t word;
        while (*f && *f != '%') ++f;
        TRY(append(b, plain, (size_t)(f - plain)));
        if (!*f) break;
        ++f;
        while (*f && strchr("-+ #0", *f)) {
            if (*f == '-') left = 1;
            if (flag_count < 5 && !memchr(flags, *f, flag_count)) flags[flag_count++] = *f;
            ++f;
        }
        if (*f == '*') {
            TRY(next_integer(c, a, &word));
            width = (int32_t)word;
            if (width < 0) {
                width = -width;
                if (!left) flags[flag_count++] = '-';
                left = 1;
            }
            ++f;
        } else while (*f >= '0' && *f <= '9' && width < 1000000) width = width * 10 + (*f++ - '0');
        if (*f == '.') {
            ++f;
            precision = 0;
            if (*f == '*') {
                TRY(next_integer(c, a, &word));
                precision = (int32_t)word < 0 ? -1 : (int32_t)word;
                ++f;
            } else while (*f >= '0' && *f <= '9' && precision < 1000000) precision = precision * 10 + (*f++ - '0');
        }
        /* length: -2 hh, -1 h, 0 int, 1 64-bit, 2 long double */
        for (;; ++f) {
            if (*f == 'h') --length;
            else if (*f == 'l' || *f == 'q' || *f == 'j' || *f == 'z' || *f == 't') length = 1;
            else if (*f == 'L') length = 2;
            else break;
        }
        flags[flag_count] = 0;
        if (*f == '%') {
            TRY(append(b, "%", 1));
        } else if (*f == 's' || *f == 'c') {
            uint64_t size;
            char one;
            TRY(next_integer(c, a, &word));
            if (length > 0) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION; /* wide text */
            if (*f == 'c') {
                one = (char)word;
                size = 1;
            } else if (!word) size = precision >= 0 && precision < 6 ? (uint64_t)precision : 6;
            else TRY(text_length(c, word, precision >= 0 ? (uint64_t)precision : UINT64_MAX, &size));
            if (size > LIBC_TEXT_LIMIT) return XXEMUL_STATUS_LIMIT_REACHED;
            if (!left) TRY(pad(b, ' ', (int64_t)width - (int64_t)size));
            if (*f == 'c') TRY(append(b, &one, 1));
            else if (!word) TRY(append(b, "(null)", (size_t)size));
            else {
                uint64_t done;
                for (done = 0; done < size; done += sizeof(small)) {
                    size_t chunk = size - done < sizeof(small) ? (size_t)(size - done) : sizeof(small);
                    TRY(get(c, word + done, small, chunk));
                    TRY(append(b, small, chunk));
                }
            }
            if (left) TRY(pad(b, ' ', (int64_t)width - (int64_t)size));
        } else if (*f && strchr("diouxXp", *f)) {
            TRY(next_integer(c, a, &word));
            if (width > 400 || precision > 400) return XXEMUL_STATUS_LIMIT_REACHED;
            if (*f == 'p') {
                char pointer[24];
                snprintf(pointer, sizeof(pointer), "0x%" PRIx64, word);
                written = snprintf(small, sizeof(small), left ? "%-*s" : "%*s", width, pointer);
            } else {
                int is_signed = *f == 'd' || *f == 'i';
                if (length <= -2) word = is_signed ? (uint64_t)(int64_t)(int8_t)word : (uint8_t)word;
                else if (length == -1) word = is_signed ? (uint64_t)(int64_t)(int16_t)word : (uint16_t)word;
                else if (!length) word = is_signed ? (uint64_t)(int64_t)(int32_t)word : (uint32_t)word;
                snprintf(spec, sizeof(spec), "%%%s*.*ll%c", flags, *f);
                written = snprintf(small, sizeof(small), spec, width, precision, (long long)word);
            }
            if (written < 0) return XXEMUL_STATUS_INVALID_ARGUMENT;
            TRY(append(b, small, (size_t)written));
        } else if (*f && strchr("fFeEgGaA", *f)) {
            double value;
            char *number;
            xxemul_status status;
            TRY(next_double(c, a, length == 2, &value));
            snprintf(spec, sizeof(spec), "%%%s*.*%c", flags, *f);
            written = snprintf(small, sizeof(small), spec, width, precision, value);
            if (written < 0) return XXEMUL_STATUS_INVALID_ARGUMENT;
            if ((size_t)written < sizeof(small)) TRY(append(b, small, (size_t)written));
            else {
                number = (char *)malloc((size_t)written + 1);
                if (!number) return XXEMUL_STATUS_OUT_OF_MEMORY;
                snprintf(number, (size_t)written + 1, spec, width, precision, value);
                status = append(b, number, (size_t)written);
                free(number);
                TRY(status);
            }
        } else {
            xapkemul_host_log(&c->libc->output, 2, "[native libc] %s: unsupported conversion %%%c\n", c->name, *f ? *f : '?');
            return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        }
        ++f;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status formatted(libc_call *c, uint64_t format, arguments *a, buffer *b)
{
    char *f;
    xxemul_status status;
    memset(b, 0, sizeof(*b));
    TRY(text(c, format, &f));
    status = format_text(c, f, a, b);
    free(f);
    if (status != XXEMUL_STATUS_OK) free(b->data);
    return status;
}
static xxemul_status print_to(libc_call *c, uint64_t to, uint64_t room, uint64_t format, arguments *a)
{
    buffer b;
    xxemul_status status = formatted(c, format, a, &b);
    if (status != XXEMUL_STATUS_OK) return status;
    if (room) {
        size_t size = b.size < room ? b.size : (size_t)room - 1;
        b.data[size] = 0;
        status = put(c, to, b.data, size + 1);
    }
    A(0) = (uint32_t)b.size;
    free(b.data);
    return status;
}
static xxemul_status do_snprintf(libc_call *c)
{
    arguments a;
    direct_arguments(c, 3, &a);
    return print_to(c, A(0), A(1), A(2), &a);
}
static xxemul_status do_vsnprintf(libc_call *c)
{
    arguments a;
    TRY(list_arguments(c, A(3), &a));
    return print_to(c, A(0), A(1), A(2), &a);
}
static xxemul_status do_vasprintf(libc_call *c)
{
    arguments a;
    buffer b;
    uint64_t block, to = A(0);
    xxemul_status status;
    TRY(list_arguments(c, A(2), &a));
    TRY(formatted(c, A(1), &a, &b));
    status = heap_take(c, b.size + 1, &block);
    if (status == XXEMUL_STATUS_OK && block) status = put(c, block, b.data, b.size + 1);
    A(0) = block ? (uint32_t)b.size : UINT32_MAX;
    free(b.data);
    TRY(status);
    return put64(c, to, block);
}

/* Standard streams go to the host log, one line at a time. */
static void flush_line(native_libc *l)
{
    if (!l->line_size) return;
    l->line[l->line_size] = 0;
    xapkemul_host_log(&l->output, l->line_stream, "[native] %s\n", l->line);
    l->line_size = 0;
}
static int standard_stream(const native_libc *l, uint64_t file)
{
    if (file == l->files + 152) return 1;
    return file == l->files + 304 ? 2 : 0;
}
static xxemul_status write_stream(libc_call *c, uint64_t file, const char *data, size_t size)
{
    native_libc *l = c->libc;
    int stream = standard_stream(l, file);
    size_t i;
    if (!stream) {
        xapkemul_host_log(&l->output, 2, "[native libc] %s: not an open stream: 0x%" PRIx64 "\n", c->name, file);
        return XXEMUL_STATUS_ADDRESS_FAULT;
    }
    if (stream != l->line_stream) flush_line(l);
    l->line_stream = stream;
    for (i = 0; i < size; ++i) {
        if (data[i] != '\n') l->line[l->line_size++] = data[i];
        if (data[i] == '\n' || l->line_size == sizeof(l->line) - 1) flush_line(l);
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status print_stream(libc_call *c, uint64_t format, arguments *a)
{
    buffer b;
    xxemul_status status = formatted(c, format, a, &b);
    if (status != XXEMUL_STATUS_OK) return status;
    status = write_stream(c, A(0), b.data, b.size);
    A(0) = (uint32_t)b.size;
    free(b.data);
    return status;
}
static xxemul_status do_fprintf(libc_call *c)
{
    arguments a;
    direct_arguments(c, 2, &a);
    return print_stream(c, A(1), &a);
}
static xxemul_status do_vfprintf(libc_call *c)
{
    arguments a;
    TRY(list_arguments(c, A(2), &a));
    return print_stream(c, A(1), &a);
}
static xxemul_status do_fwrite(libc_call *c)
{
    char b[512];
    uint64_t size = A(1) * A(2), done;
    if (A(1) && size / A(1) != A(2)) return XXEMUL_STATUS_ADDRESS_FAULT;
    for (done = 0; done < size; done += sizeof(b)) {
        size_t chunk = size - done < sizeof(b) ? (size_t)(size - done) : sizeof(b);
        TRY(get(c, A(0) + done, b, chunk));
        TRY(write_stream(c, A(3), b, chunk));
    }
    A(0) = A(1) ? A(2) : 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_fputc(libc_call *c)
{
    char byte = (char)A(0);
    A(0) = (uint8_t)A(0);
    return write_stream(c, A(1), &byte, 1);
}
static xxemul_status do_fflush(libc_call *c)
{
    flush_line(c->libc);
    A(0) = 0;
    return XXEMUL_STATUS_OK;
}

/* ---- formatted input ------------------------------------------------------ */
static int is_space(char v)
{
    return v == ' ' || (v >= 9 && v <= 13);
}
static xxemul_status scan_text(libc_call *c, const char *s, const char *f, arguments *a)
{
    const char *start = s;
    uint32_t assigned = 0;
    int failed = 0; /* 1 mismatch, 2 end of input */
    while (*f && !failed) {
        int skip = 0, length = 0, size;
        size_t width = 0, n = 0;
        uint64_t to = 0;
        if (is_space(*f)) {
            while (is_space(*s)) ++s;
            ++f;
            continue;
        }
        if (*f != '%' || f[1] == '%') {
            if (*f == '%') {
                ++f;
                while (is_space(*s)) ++s;
            }
            if (*s != *f) failed = *s ? 1 : 2;
            else ++s;
            ++f;
            continue;
        }
        ++f;
        if (*f == '*') skip = 1, ++f;
        while (*f >= '0' && *f <= '9' && width < 1000000) width = width * 10 + (size_t)(*f++ - '0');
        for (;; ++f) {
            if (*f == 'h') --length;
            else if (*f == 'l' || *f == 'q' || *f == 'j' || *f == 'z' || *f == 't') length = 1;
            else if (*f == 'L') length = 2;
            else break;
        }
        if (!*f || !strchr("diuoxXpfFeEgGaAsc[n", *f)) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        size = length >= 1 || *f == 'p' ? 8 : length == 0 ? 4 : length == -1 ? 2 : 1;
        if (*f == 'n') {
            uint64_t count = (uint64_t)(s - start);
            if (!skip) {
                TRY(next_integer(c, a, &to));
                TRY(put(c, to, &count, (size_t)size));
            }
            ++f;
            continue;
        }
        if (*f != 'c' && *f != '[')
            while (is_space(*s)) ++s;
        if (!*s) {
            failed = 2;
            break;
        }
        if (*f == 's' || *f == 'c' || *f == '[') {
            char allowed[256];
            char kind = *f;
            size_t i, limit = width ? width : kind == 'c' ? 1 : (size_t)-1;
            memset(allowed, kind == 'c', sizeof(allowed));
            if (kind == 's')
                for (i = 1; i < 256; ++i) allowed[i] = !is_space((char)i);
            if (kind == '[') {
                int invert = f[1] == '^', first = 1;
                f += invert ? 2 : 1;
                for (; *f && (*f != ']' || first); ++f, first = 0) {
                    unsigned low = (uint8_t)*f, high = low;
                    if (f[1] == '-' && f[2] && f[2] != ']') {
                        high = (uint8_t)f[2];
                        f += 2;
                    }
                    for (; low <= high; ++low) allowed[low] = 1;
                }
                if (!*f) return XXEMUL_STATUS_INVALID_ARGUMENT;
                if (invert)
                    for (i = 1; i < 256; ++i) allowed[i] = !allowed[i];
                allowed[0] = 0;
            }
            while (n < limit && s[n] && allowed[(uint8_t)s[n]]) ++n;
            if (!n || (kind == 'c' && n < limit)) {
                failed = n ? 2 : 1;
                break;
            }
            if (!skip) {
                TRY(next_integer(c, a, &to));
                TRY(put(c, to, s, n));
                if (kind != 'c') TRY(put(c, to + n, "", 1));
                ++assigned;
            }
            s += n;
        } else {
            char number[400], *end;
            uint64_t integer = 0;
            double real = 0.0;
            int floating = strchr("fFeEgGaA", *f) != NULL;
            size_t limit = width && width < sizeof(number) - 1 ? width : sizeof(number) - 1;
            while (n < limit && s[n] && !is_space(s[n])) number[n] = s[n], ++n;
            number[n] = 0;
            if (floating) real = strtod(number, &end);
            else {
                int base = *f == 'i' ? 0 : *f == 'o' ? 8 : strchr("xXp", *f) ? 16 : 10;
                integer = *f == 'd' || *f == 'i' ? (uint64_t)strtoll(number, &end, base) : strtoull(number, &end, base);
            }
            if (end == number) {
                failed = 1;
                break;
            }
            s += end - number;
            if (!skip) {
                TRY(next_integer(c, a, &to));
                if (!floating) TRY(put(c, to, &integer, (size_t)size));
                else if (length == 2) {
                    uint8_t q[16];
                    double_to_quad(real, q);
                    TRY(put(c, to, q, 16));
                } else if (length == 1) TRY(put(c, to, &real, 8));
                else {
                    float single = (float)real;
                    TRY(put(c, to, &single, 4));
                }
                ++assigned;
            }
        }
        ++f;
    }
    A(0) = !assigned && failed == 2 ? UINT32_MAX : assigned;
    return XXEMUL_STATUS_OK;
}
static xxemul_status scan(libc_call *c, arguments *a)
{
    char *s, *f;
    xxemul_status status;
    TRY(text(c, A(0), &s));
    status = text(c, A(1), &f);
    if (status == XXEMUL_STATUS_OK) status = scan_text(c, s, f, a);
    free(s);
    free(f);
    return status;
}
static xxemul_status do_sscanf(libc_call *c)
{
    arguments a;
    direct_arguments(c, 2, &a);
    return scan(c, &a);
}
static xxemul_status do_vsscanf(libc_call *c)
{
    arguments a;
    TRY(list_arguments(c, A(2), &a));
    return scan(c, &a);
}

/* ---- threads: exactly one exists, so every lock is free -------------------- */
static xxemul_status do_zero(libc_call *c)
{
    A(0) = 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_nothing(libc_call *c)
{
    (void)c;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_pthread_create(libc_call *c)
{
    A(0) = B_EAGAIN;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_pthread_timedwait(libc_call *c)
{
    A(0) = B_ETIMEDOUT;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_pthread_self(libc_call *c)
{
    A(0) = c->libc->data + D_THREAD;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_key_create(libc_call *c)
{
    uint64_t to = A(0);
    if (c->libc->key_count == LIBC_KEYS) {
        A(0) = B_EAGAIN;
        return XXEMUL_STATUS_OK;
    }
    A(0) = 0;
    return put32(c, to, c->libc->key_count++);
}
static xxemul_status do_getspecific(libc_call *c)
{
    uint32_t key = (uint32_t)A(0);
    A(0) = key < c->libc->key_count ? c->libc->keys[key] : 0;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_setspecific(libc_call *c)
{
    uint32_t key = (uint32_t)A(0);
    A(0) = key < c->libc->key_count ? 0 : B_EINVAL;
    if (!A(0)) c->libc->keys[key] = A(1);
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_pthread_once(libc_call *c)
{
    uint32_t done;
    uint64_t control = A(0);
    TRY(get32(c, control, &done));
    A(0) = 0;
    if (done) return XXEMUL_STATUS_OK;
    if (c->libc->once_depth == LIBC_ONCE) return XXEMUL_STATUS_LIMIT_REACHED;
    TRY(put32(c, control, 2));
    c->libc->once_return[c->libc->once_depth++] = c->s.gpr[30];
    c->s.gpr[30] = c->libc->data + D_ONCE;
    c->s.pc = A(1);
    c->jumped = 1;
    return XXEMUL_STATUS_OK;
}

/* ---- system ---------------------------------------------------------------- */
static xxemul_status do_errno(libc_call *c)
{
    A(0) = c->libc->data + D_ERRNO;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_abort(libc_call *c)
{
    flush_line(c->libc);
    xapkemul_host_log(&c->libc->output, 2, "[native libc] the library called %s\n", c->name);
    return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
}
static xxemul_status do_abort_message(libc_call *c)
{
    char *s;
    TRY(text(c, A(0), &s));
    xapkemul_host_log(&c->libc->output, 2, "[native libc] abort message: %s\n", s);
    free(s);
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_no_file(libc_call *c) /* path lookups */
{
    return fail_errno(c, B_ENOENT, UINT64_MAX);
}
static xxemul_status do_no_file_pointer(libc_call *c)
{
    return fail_errno(c, B_ENOENT, 0);
}
static xxemul_status do_denied(libc_call *c) /* changes to the file system */
{
    return fail_errno(c, B_EACCES, UINT64_MAX);
}
static xxemul_status do_getcwd(libc_call *c)
{
    if (!A(0) || A(1) < 2) return fail_errno(c, A(0) ? B_ERANGE : B_EINVAL, 0);
    return put(c, A(0), "/", 2);
}
static xxemul_status do_sysconf(libc_call *c)
{
    switch ((uint32_t)A(0)) {
        case 0x27:
        case 0x28: A(0) = 4096; return XXEMUL_STATUS_OK; /* page size */
        case 0x60:
        case 0x61: A(0) = 1; return XXEMUL_STATUS_OK; /* processors */
        default: return fail_errno(c, B_EINVAL, UINT64_MAX);
    }
}
static xxemul_status do_syscall(libc_call *c)
{
    if (A(0) == 178) A(0) = 1; /* gettid */
    else if (A(0) == 98 && (A(2) & 127) == 1) A(0) = 0; /* futex wake: no waiters */
    else if (A(0) == 98) return fail_errno(c, B_EAGAIN, UINT64_MAX);
    else return fail_errno(c, B_ENOSYS, UINT64_MAX);
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_clock_gettime(libc_call *c)
{
    struct timespec now;
    uint64_t to = A(1);
    if (!timespec_get(&now, TIME_UTC)) return fail_errno(c, B_EINVAL, UINT64_MAX);
    A(0) = 0;
    TRY(put64(c, to, (uint64_t)now.tv_sec));
    return put64(c, to + 8, (uint64_t)now.tv_nsec);
}
static xxemul_status do_time(libc_call *c)
{
    uint64_t to = A(0);
    A(0) = (uint64_t)time(NULL);
    return to ? put64(c, to, A(0)) : XXEMUL_STATUS_OK;
}
static xxemul_status do_property_get(libc_call *c)
{
    uint64_t to = A(1);
    A(0) = 0;
    return put(c, to, "", 1);
}
static xxemul_status do_strerror(libc_call *c)
{
    char message[32];
    size_t size;
    uint64_t to = A(1);
    snprintf(message, sizeof(message), "Error %d", (int)(int32_t)A(0));
    size = strlen(message) + 1;
    if (size > A(2)) {
        A(0) = B_ERANGE;
        return XXEMUL_STATUS_OK;
    }
    A(0) = 0;
    return put(c, to, message, size);
}
static xxemul_status do_setlocale(libc_call *c)
{
    A(0) = c->libc->data + D_C;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_newlocale(libc_call *c)
{
    A(0) = c->libc->data + D_LOCALE;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_uselocale(libc_call *c)
{
    A(0) = UINT64_MAX; /* LC_GLOBAL_LOCALE */
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_localeconv(libc_call *c)
{
    A(0) = c->libc->data + D_LCONV;
    return XXEMUL_STATUS_OK;
}
static xxemul_status do_mb_cur_max(libc_call *c)
{
    A(0) = 4;
    return XXEMUL_STATUS_OK;
}
/* The library is the only module: enter the callback in place of the caller,
 * so its result is also the result of the iteration. The unwinder needs this. */
static xxemul_status do_iterate_phdr(libc_call *c)
{
    uint8_t header[64];
    uint64_t info = c->libc->data + D_PHDR, bias = c->libc->load_bias, offset = 0, callback = A(0);
    unsigned i;
    TRY(get(c, bias, header, sizeof(header)));
    if (memcmp(header, "\177ELF", 4)) return XXEMUL_STATUS_UNSUPPORTED_IMAGE;
    for (i = 0; i < 8; ++i) offset |= (uint64_t)header[32 + i] << (i * 8);
    TRY(put64(c, info, bias));
    TRY(put64(c, info + 8, c->libc->data + D_EMPTY));
    TRY(put64(c, info + 16, bias + offset));
    TRY(put64(c, info + 24, header[56] | (uint64_t)header[57] << 8));
    TRY(put64(c, info + 32, 1));
    A(2) = A(1);
    A(0) = info;
    A(1) = 64;
    c->s.pc = callback;
    c->jumped = 1;
    return XXEMUL_STATUS_OK;
}

/* Sorted by name. A NULL handler binds but stops the guest when called. */
typedef struct libc_entry {
    const char *name;
    libc_handler handler;
} libc_entry;
static const libc_entry entries[] = {
    {"__ctype_get_mb_cur_max", do_mb_cur_max},
    {"__cxa_atexit", do_zero}, /* the process ends with the emulator */
    {"__cxa_finalize", do_nothing},
    {"__errno", do_errno},
    {"__memcpy_chk", do_memcpy_chk},
    {"__stack_chk_fail", do_abort},
    {"__system_property_get", do_property_get},
    {"abort", do_abort},
    {"android_set_abort_message", do_abort_message},
    {"btowc", do_wide_ascii},
    {"calloc", do_calloc},
    {"chdir", do_no_file},
    {"clock_gettime", do_clock_gettime},
    {"close", do_denied},
    {"closedir", do_denied},
    {"closelog", do_nothing},
    {"cos", do_cos},
    {"dl_iterate_phdr", do_iterate_phdr},
    {"exp", do_exp},
    {"exp2", do_exp2},
    {"expf", do_expf},
    {"fchmod", do_denied},
    {"fchmodat", do_denied},
    {"fclose", NULL},
    {"fdopendir", do_no_file_pointer},
    {"fflush", do_fflush},
    {"fmod", do_fmod},
    {"fopen", do_no_file_pointer},
    {"fprintf", do_fprintf},
    {"fputc", do_fputc},
    {"fputwc", NULL},
    {"fread", NULL},
    {"free", do_free},
    {"freelocale", do_nothing},
    {"fseek", NULL},
    {"fseeko", NULL},
    {"fstat", do_denied},
    {"ftello", NULL},
    {"ftruncate", do_denied},
    {"fwrite", do_fwrite},
    {"getauxval", do_zero},
    {"getc", NULL},
    {"getcwd", do_getcwd},
    {"getenv", do_zero},
    {"getwc", NULL},
    {"iswalpha_l", do_iswalpha},
    {"iswblank_l", do_iswblank},
    {"iswcntrl_l", do_iswcntrl},
    {"iswdigit_l", do_iswdigit},
    {"iswlower_l", do_iswlower},
    {"iswprint_l", do_iswprint},
    {"iswpunct_l", do_iswpunct},
    {"iswspace_l", do_iswspace},
    {"iswupper_l", do_iswupper},
    {"iswxdigit_l", do_iswxdigit},
    {"link", do_denied},
    {"localeconv", do_localeconv},
    {"log1p", do_log1p},
    {"log2", do_log2},
    {"lstat", do_no_file},
    {"malloc", do_malloc},
    {"mbrlen", do_mbrlen},
    {"mbrtowc", do_mbrtowc},
    {"mbsnrtowcs", do_mbsnrtowcs},
    {"mbsrtowcs", do_mbsrtowcs},
    {"mbtowc", do_mbtowc},
    {"memchr", do_memchr},
    {"memcmp", do_memcmp},
    {"memcpy", do_memcpy},
    {"memmove", do_memcpy},
    {"memset", do_memset},
    {"mkdir", do_denied},
    {"nanosleep", do_zero},
    {"newlocale", do_newlocale},
    {"open", do_no_file},
    {"openat", do_no_file},
    {"opendir", do_no_file_pointer},
    {"openlog", do_nothing},
    {"pathconf", do_no_file},
    {"posix_memalign", do_posix_memalign},
    {"pow", do_pow},
    {"powl", do_powl},
    {"pthread_cond_broadcast", do_zero},
    {"pthread_cond_destroy", do_zero},
    {"pthread_cond_signal", do_zero},
    {"pthread_cond_timedwait", do_pthread_timedwait},
    {"pthread_cond_wait", NULL}, /* nothing could ever wake it */
    {"pthread_create", do_pthread_create},
    {"pthread_detach", do_zero},
    {"pthread_getspecific", do_getspecific},
    {"pthread_join", NULL},
    {"pthread_key_create", do_key_create},
    {"pthread_key_delete", do_zero},
    {"pthread_mutex_destroy", do_zero},
    {"pthread_mutex_init", do_zero},
    {"pthread_mutex_lock", do_zero},
    {"pthread_mutex_trylock", do_zero},
    {"pthread_mutex_unlock", do_zero},
    {"pthread_mutexattr_destroy", do_zero},
    {"pthread_mutexattr_init", do_zero},
    {"pthread_mutexattr_settype", do_zero},
    {"pthread_once", do_pthread_once},
    {"pthread_rwlock_rdlock", do_zero},
    {"pthread_rwlock_unlock", do_zero},
    {"pthread_rwlock_wrlock", do_zero},
    {"pthread_self", do_pthread_self},
    {"pthread_setspecific", do_setspecific},
    {"readdir", do_no_file_pointer},
    {"readlink", do_no_file},
    {"realloc", do_realloc},
    {"realpath", do_no_file_pointer},
    {"remove", do_no_file},
    {"rename", do_no_file},
    {"sendfile", do_denied},
    {"setlocale", do_setlocale},
    {"sin", do_sin},
    {"sincos", do_sincos},
    {"sincosl", do_sincosl},
    {"snprintf", do_snprintf},
    {"sqrtl", do_sqrtl},
    {"sscanf", do_sscanf},
    {"stat", do_no_file},
    {"statvfs", do_no_file},
    {"strcasecmp", do_strcasecmp},
    {"strcmp", do_strcmp},
    {"strcoll_l", do_strcmp},
    {"strerror_r", do_strerror},
    {"strftime_l", NULL},
    {"strlen", do_strlen},
    {"strncmp", do_strncmp},
    {"strtod", do_strtod},
    {"strtof", do_strtof},
    {"strtol", do_strtol},
    {"strtold", do_strtold},
    {"strtold_l", do_strtold},
    {"strtoll", do_strtol},
    {"strtoll_l", do_strtol},
    {"strtoul", do_strtoul},
    {"strtoull", do_strtoul},
    {"strtoull_l", do_strtoul},
    {"strxfrm_l", do_strxfrm},
    {"swprintf", NULL},
    {"symlink", do_denied},
    {"syscall", do_syscall},
    {"sysconf", do_sysconf},
    {"syslog", do_nothing},
    {"tan", do_tan},
    {"tanh", do_tanh},
    {"time", do_time},
    {"towlower_l", do_towlower},
    {"towupper_l", do_towupper},
    {"truncate", do_no_file},
    {"ungetc", NULL},
    {"ungetwc", NULL},
    {"unlinkat", do_no_file},
    {"uselocale", do_uselocale},
    {"utimensat", do_no_file},
    {"vasprintf", do_vasprintf},
    {"vfprintf", do_vfprintf},
    {"vsnprintf", do_vsnprintf},
    {"vsscanf", do_vsscanf},
    {"wcrtomb", do_wcrtomb},
    {"wcscoll_l", do_wcscoll},
    {"wcslen", do_wcslen},
    {"wcsnrtombs", do_wcsnrtombs},
    {"wcstod", NULL},
    {"wcstof", NULL},
    {"wcstol", NULL},
    {"wcstold", NULL},
    {"wcstoll", NULL},
    {"wcstoul", NULL},
    {"wcstoull", NULL},
    {"wcsxfrm_l", NULL},
    {"wctob", do_wide_ascii},
    {"wmemchr", do_wmemchr},
    {"wmemcmp", do_wmemcmp},
};
#define ENTRY_COUNT (sizeof(entries) / sizeof(*entries))

int native_libc_find(const char *name)
{
    size_t low = 0, high = ENTRY_COUNT;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = strcmp(name, entries[middle].name);
        if (!order) return (int)middle;
        if (order < 0) high = middle;
        else low = middle + 1;
    }
    return -1;
}
native_libc *native_libc_create(const xapkemul_host_output *output, uint64_t load_bias, uint64_t data, uint64_t files, uint64_t heap, uint64_t heap_size)
{
    native_libc *l = (native_libc *)calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->output = *output;
    l->load_bias = load_bias;
    l->data = data;
    l->files = files;
    l->heap = heap;
    l->heap_size = heap_size;
    return l;
}
void native_libc_destroy(native_libc *l)
{
    size_t i;
    if (!l) return;
    flush_line(l);
    for (i = 0; i < LIBC_CLASSES; ++i) free(l->lists[i].blocks);
    free(l);
}
xxemul_status native_libc_prepare(native_libc *l, xxemul *cpu)
{
    static const uint8_t set_thread[8] = {0x40, 0xd0, 0x1b, 0xd5, 0xc0, 0x03, 0x5f, 0xd6}; /* msr tpidr_el0, x0; ret */
    static const uint8_t none[14] = {127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127, 127};
    libc_call call = {0}, *c = &call;
    unsigned i;
    c->libc = l;
    c->cpu = cpu;
    c->name = "libc setup";
    /* Bionic keeps the stack guard in TLS slot 5. */
    TRY(put64(c, l->data + D_THREAD + 40, UINT64_C(0x78656d756c230a00)));
    TRY(put(c, l->data + D_C, "C", 2));
    TRY(put(c, l->data + D_POINT, ".", 2));
    TRY(put64(c, l->data + D_LCONV, l->data + D_POINT));
    for (i = 1; i < 10; ++i) TRY(put64(c, l->data + D_LCONV + i * 8, l->data + D_EMPTY));
    TRY(put(c, l->data + D_LCONV + 80, none, sizeof(none)));
    TRY(put(c, l->data + D_STUB, set_thread, sizeof(set_thread)));
    TRY(xxemul_get_arm_state(cpu, &c->s));
    A(0) = l->data + D_THREAD;
    c->s.pc = l->data + D_STUB;
    TRY(xxemul_set_arm_state(cpu, &c->s));
    return xxemul_step(cpu, NULL);
}
xxemul_status native_libc_words(native_libc *l, xxemul *cpu, const char *prototype, int form, unsigned fixed, uint64_t list, uint32_t *words,
                                size_t capacity, size_t *count)
{
    libc_call call, *c = &call;
    arguments a;
    const char *p = prototype;
    *count = 0;
    memset(&call, 0, sizeof(call));
    call.libc = l;
    call.cpu = cpu;
    call.name = "JNI call";
    TRY(xxemul_get_arm_state(cpu, &call.s));
    memset(&a, 0, sizeof(a));
    if (form == 0) direct_arguments(c, fixed, &a);
    else if (form == 1) TRY(list_arguments(c, list, &a));
    if (*p++ != '(') return XXEMUL_STATUS_INVALID_ARGUMENT;
    for (; *p && *p != ')'; ++p) {
        char type = *p;
        uint64_t value;
        while (*p == '[') ++p;
        if (*p == 'L') p = strchr(p, ';');
        if (!p || !*p || *count + 2 > capacity) return XXEMUL_STATUS_INVALID_ARGUMENT;
        if (form == 2) {
            TRY(get64(c, list, &value));
            list += 8;
        } else if (type == 'F' || type == 'D') {
            double number;
            TRY(next_double(c, &a, 0, &number));
            memcpy(&value, &number, 8);
            if (type == 'F') { /* promoted by the caller */
                float single = (float)number;
                uint32_t bits;
                memcpy(&bits, &single, 4);
                value = bits;
            }
        } else TRY(next_integer(c, &a, &value));
        if (type == 'Z') value = (uint8_t)value != 0;
        else if (type == 'B') value = (uint32_t)(int32_t)(int8_t)value;
        else if (type == 'C') value = (uint16_t)value;
        else if (type == 'S') value = (uint32_t)(int32_t)(int16_t)value;
        words[(*count)++] = (uint32_t)value;
        if (type == 'J' || type == 'D') words[(*count)++] = (uint32_t)(value >> 32);
    }
    return *p == ')' ? XXEMUL_STATUS_OK : XXEMUL_STATUS_INVALID_ARGUMENT;
}
int native_libc_owns(const native_libc *l, uint64_t pc)
{
    return l && pc == l->data + D_ONCE;
}
xxemul_status native_libc_call(native_libc *l, xxemul *cpu, int index)
{
    libc_call call;
    memset(&call, 0, sizeof(call));
    call.libc = l;
    call.cpu = cpu;
    TRY(xxemul_get_arm_state(cpu, &call.s));
    if (index < 0) { /* pthread_once initializer returned */
        if (!l->once_depth) return XXEMUL_STATUS_ADDRESS_FAULT;
        call.s.gpr[30] = l->once_return[--l->once_depth];
        call.s.gpr[0] = 0;
    } else {
        call.name = entries[index].name;
        if (!entries[index].handler) {
            xapkemul_host_log(&l->output, 2, "[native ELF] unsupported Android service call: %s\n", call.name);
            return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        }
        TRY(entries[index].handler(&call));
    }
    if (!call.jumped) call.s.pc = call.s.gpr[30];
    return xxemul_set_arm_state(cpu, &call.s);
}
