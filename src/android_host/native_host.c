/* Android shared objects run in xxemul-owned guest memory. Imported Android
 * services and the small JNI subset below are explicit, bounded models. */
#include "native_host.h"
#include "native_libc.h"
#include <xxemul/xxemul_elf.h>
#include <xxfclib/formats/installer/apk/xx_apk.h>
#include <xxfclib/io/xx_io.h>
#include <xxfclib/memory/xx_memory.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NATIVE_LIBRARIES 16u
#define NATIVE_IMPORTS 256u
/* An AArch64 library gets a C library model with its own heap. */
#define NATIVE_A64_AUXILIARY (192u * 1024u * 1024u)
#define NATIVE_A64_STACK (8u * 1024u * 1024u)
#define NATIVE_A64_MEMORY (288u * 1024u * 1024u)
#define NATIVE_A64_THUNKS 0x6000u
#define NATIVE_A64_DATA 0x8000u
#define NATIVE_A64_HEAP 0x10000u
#define NATIVE_SLICE UINT64_C(4000000)
/* Budget of one AArch64 call when nobody can stop it between slices. */
#define NATIVE_A64_STEPS UINT64_C(4000000000)
#define NATIVE_JNI_SLOTS 248u
#define NATIVE_LIMIT (64u * 1024u * 1024u)
#define NATIVE_ARGS 64u
typedef struct native_argument {
    uint64_t value;
    unsigned wide;
} native_argument;
typedef struct native_import {
    char name[64];
    uint64_t address;
    int service; /* in the C library model, or -1 */
} native_import;
typedef struct native_module {
    char name[256];
    xapkemul_native_host *host;
    xxemul_elf_shared *elf;
    xxemul *cpu;
    xxemul_elf_shared_info info;
    native_import imports[NATIVE_IMPORTS];
    size_t import_count, heap_used;
    uint64_t sentinel, jni, java_vm;
    native_libc *libc; /* AArch64 only */
    unsigned active; /* nested native_call depth */
    int ready;
} native_module;
struct xapkemul_native_host {
    xx_io_device *device;
    xx_apk apk;
    const char *abi;
    xapkemul_host_output output;
    native_module modules[NATIVE_LIBRARIES];
    size_t module_count;
    uint64_t max_steps, steps;
    int trace;
    xapkemul_native_trace_fn trace_fn;
    void *trace_context;
    xapkemul_native_yield_fn yield;
    void *yield_context;
    xxemul_dex_vm *vm;
};

/* Keep the existing preference order and consider the legacy MIPS ABIs last. */
static const char *const native_abis[] = {"x86_64", "x86", "arm64-v8a", "armeabi-v7a", "mips64", "mips"};

void xapkemul_host_log(const xapkemul_host_output *output, int stream, const char *format, ...)
{
    char buffer[1024];
    char *message = buffer;
    int length;
    va_list arguments;

    va_start(arguments, format);
    if (!output->callback) {
        vfprintf(stream == 2 ? stderr : stdout, format, arguments);
        va_end(arguments);
        return;
    }
    length = vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length <= 0) return;
    if ((size_t)length >= sizeof(buffer)) {
        message = (char *)malloc((size_t)length + 1);
        if (!message) return;
        va_start(arguments, format);
        vsnprintf(message, (size_t)length + 1, format, arguments);
        va_end(arguments);
    }
    output->callback(output->context, stream, message, (size_t)length);
    if (message != buffer) free(message);
}

void xapkemul_native_host_set_trace(xapkemul_native_host *host, xapkemul_native_trace_fn trace, void *context)
{
    if (!host) return;
    host->trace_fn = trace;
    host->trace_context = context;
}

void xapkemul_native_host_set_yield(xapkemul_native_host *host, xapkemul_native_yield_fn yield, void *context)
{
    if (!host) return;
    host->yield = yield;
    host->yield_context = context;
}

void xapkemul_native_host_set_vm(xapkemul_native_host *host, xxemul_dex_vm *vm)
{
    if (host) host->vm = vm;
}

void xapkemul_native_host_set_output(xapkemul_native_host *host, xapkemul_host_output output)
{
    if (host) host->output = output;
}

static unsigned pointer_size(const native_module *m)
{
    return m->info.mode == XXEMUL_MODE_X86_64 || m->info.mode == XXEMUL_MODE_ARM_A64 || m->info.mode == XXEMUL_MODE_MIPS64 ||
                   m->info.mode == XXEMUL_MODE_MIPS64_BE
               ? 8u
               : 4u;
}
static xxemul_status write_word(native_module *m, uint64_t at, uint64_t value, unsigned size)
{
    uint8_t bytes[8];
    unsigned i;
    for (i = 0; i < size; ++i) bytes[i] = (uint8_t)(value >> (i * 8));
    return xxemul_write_memory(m->cpu, at, bytes, size);
}
static xxemul_status read_word(native_module *m, uint64_t at, uint64_t *value, unsigned size)
{
    uint8_t bytes[8];
    unsigned i;
    xxemul_status status = xxemul_read_memory(m->cpu, at, bytes, size);
    *value = 0;
    if (status == XXEMUL_STATUS_OK)
        for (i = 0; i < size; ++i) *value |= (uint64_t)bytes[i] << (i * 8);
    return status;
}
static xxemul_status write_thunk(native_module *m, uint64_t address)
{
    /* Entry is intercepted; +4 is a real ABI return instruction. */
    static const uint8_t arm_ret[] = {0x1e, 0xff, 0x2f, 0xe1}; /* bx lr */
    static const uint8_t a64_ret[] = {0xc0, 0x03, 0x5f, 0xd6};
    static const uint8_t x86_ret[] = {0xc3};
    static const uint32_t mips_ret = UINT32_C(0x03e00008); /* jr ra */
    static const uint32_t mips_nop = 0;
    uint8_t mips_code[8];
    unsigned i;
    if (m->info.arch == XXEMUL_ARCH_X86) return xxemul_write_memory(m->cpu, address + 4, x86_ret, sizeof(x86_ret));
    if (m->info.arch == XXEMUL_ARCH_MIPS) {
        int big = m->info.mode == XXEMUL_MODE_MIPS32_BE || m->info.mode == XXEMUL_MODE_MIPS64_BE;
        for (i = 0; i < 4; ++i) {
            mips_code[big ? 3 - i : i] = (uint8_t)(mips_ret >> (i * 8));
            mips_code[4 + (big ? 3 - i : i)] = (uint8_t)(mips_nop >> (i * 8));
        }
        return xxemul_write_memory(m->cpu, address + 4, mips_code, sizeof(mips_code));
    }
    return xxemul_write_memory(m->cpu, address + 4, m->info.mode == XXEMUL_MODE_ARM_A64 ? a64_ret : arm_ret, 4);
}
static xxemul_status resolve_import(void *context, xxemul *cpu, const xxemul_elf_shared_info *info, const char *name, const char *version, int weak, uint64_t *address)
{
    static const char *const allowed[] = {"__cxa_finalize", "__cxa_atexit", "malloc", "free",    "__stack_chk_fail",        "__stack_chk_guard",
                                          "memcpy",         "__memcpy_chk", "memset", "memcmp",  "__aeabi_memcpy",          "__aeabi_memclr",
                                          "__sF",           "abort",        "fflush", "fprintf", "__gnu_Unwind_Find_exidx", "dladdr",
                                          "snprintf"};
    native_module *m = (native_module *)context;
    size_t i;
    int service = -1;
    (void)weak;
    *address = 0;
    if (version && strcmp(version, "LIBC")) return XXEMUL_STATUS_UNSUPPORTED_IMAGE;
    for (i = 0; i < sizeof(allowed) / sizeof(*allowed); ++i)
        if (!strcmp(name, allowed[i])) break;
    if (info->mode == XXEMUL_MODE_ARM_A64 && (service = native_libc_find(name)) >= 0) i = 0;
    if (i == sizeof(allowed) / sizeof(*allowed)) {
        xapkemul_host_log(&m->host->output, 2, "[native ELF] unsupported Android import: %s%s%s\n", name, version ? "@" : "", version ? version : "");
        return XXEMUL_STATUS_UNSUPPORTED_IMAGE;
    }
    for (i = 0; i < m->import_count; ++i)
        if (!strcmp(name, m->imports[i].name)) {
            *address = m->imports[i].address;
            return XXEMUL_STATUS_OK;
        }
    if (m->import_count == (info->mode == XXEMUL_MODE_ARM_A64 ? NATIVE_IMPORTS : 64u) || strlen(name) >= sizeof(m->imports[0].name)) return XXEMUL_STATUS_LIMIT_REACHED;
    m->cpu = cpu;
    m->info = *info;
    strcpy(m->imports[m->import_count].name, name);
    m->imports[m->import_count].service = service;
    *address = !strcmp(name, "__stack_chk_guard") ? info->auxiliary_address + 0x5000
               : !strcmp(name, "__sF")            ? info->auxiliary_address + 0x5100
               : info->mode == XXEMUL_MODE_ARM_A64 ? info->auxiliary_address + NATIVE_A64_THUNKS + m->import_count * 16
                                                  : info->auxiliary_address + 0x100 + m->import_count * 16;
    m->imports[m->import_count++].address = *address;
    if (!strcmp(name, "__stack_chk_guard")) return write_word(m, *address, UINT64_C(0x78656d756c230a00), pointer_size(m));
    /* Opaque guest FILE storage. Stdio entry points fail explicitly on use. */
    if (!strcmp(name, "__sF")) return XXEMUL_STATUS_OK;
    return write_thunk(m, *address);
}

static xxemul_status prepare_jni(native_module *m)
{
    uint64_t base = m->info.auxiliary_address, jni_table = base + 0x3100;
    uint64_t vm_table = base + 0x3a00;
    unsigned i, size = pointer_size(m);
    xxemul_status status;
    static const uint8_t arm_gate[] = {0x1c, 0xff, 0x2f, 0xe1}; /* bx r12 */
    m->sentinel = base;
    m->jni = base + 0x3000;
    m->java_vm = base + 0x3010;
    if (m->info.auxiliary_size < 0x11000) return XXEMUL_STATUS_LIMIT_REACHED;
    if ((status = write_word(m, m->jni, jni_table, size)) != XXEMUL_STATUS_OK || (status = write_word(m, m->java_vm, vm_table, size)) != XXEMUL_STATUS_OK) return status;
    for (i = 4; i < NATIVE_JNI_SLOTS; ++i) {
        uint64_t thunk = base + 0x800 + (uint64_t)i * 16;
        if ((status = write_thunk(m, thunk)) != XXEMUL_STATUS_OK || (status = write_word(m, jni_table + i * size, thunk, size)) != XXEMUL_STATUS_OK) return status;
    }
    for (i = 3; i < 8; ++i) {
        uint64_t thunk = base + 0x2000 + (uint64_t)i * 16;
        if ((status = write_thunk(m, thunk)) != XXEMUL_STATUS_OK || (status = write_word(m, vm_table + i * size, thunk, size)) != XXEMUL_STATUS_OK) return status;
    }
    if (m->info.arch == XXEMUL_ARCH_MIPS) return XXEMUL_STATUS_OK;
    return xxemul_write_memory(m->cpu, base + 0x10, arm_gate, sizeof(arm_gate));
}

static xxemul_status prepare_call(native_module *m, uint64_t address, const native_argument *arguments, size_t count)
{
    uint64_t top = (m->info.stack_address + m->info.stack_size - 64) & ~UINT64_C(15);
    size_t i;
    xxemul_status status;
    if (count > NATIVE_ARGS) return XXEMUL_STATUS_LIMIT_REACHED;
    if (m->info.arch == XXEMUL_ARCH_X86) {
        static const unsigned registers[] = {XXEMUL_X86_RDI, XXEMUL_X86_RSI, XXEMUL_X86_RDX, XXEMUL_X86_RCX, XXEMUL_X86_R8, XXEMUL_X86_R9};
        xxemul_x86_state state;
        memset(&state, 0, sizeof(state));
        state.flags = 2;
        state.ip = address;
        if (m->info.mode == XXEMUL_MODE_X86_64) {
            uint64_t sp = top - (((count > 6 ? count - 6 : 0) * 8 + 15) & ~(size_t)15) - 8;
            state.gpr[XXEMUL_X86_RSP] = sp;
            if ((status = write_word(m, sp, m->sentinel, 8)) != XXEMUL_STATUS_OK) return status;
            for (i = 0; i < count; ++i) {
                if (i < 6) state.gpr[registers[i]] = arguments[i].value;
                else if ((status = write_word(m, sp + 8 + (i - 6) * 8, arguments[i].value, 8)) != XXEMUL_STATUS_OK) return status;
            }
        } else {
            size_t slots = 0, slot = 0;
            uint64_t sp;
            for (i = 0; i < count; ++i) slots += arguments[i].wide ? 2 : 1;
            sp = ((top - slots * 4) & ~UINT64_C(15)) - 4;
            state.gpr[XXEMUL_X86_RSP] = sp;
            if ((status = write_word(m, sp, m->sentinel, 4)) != XXEMUL_STATUS_OK) return status;
            for (i = 0; i < count; ++i) {
                unsigned size = arguments[i].wide ? 8 : 4;
                if ((status = write_word(m, sp + 4 + slot * 4, arguments[i].value, size)) != XXEMUL_STATUS_OK) return status;
                slot += size / 4;
            }
        }
        return xxemul_set_x86_state(m->cpu, &state);
    } else if (m->info.arch == XXEMUL_ARCH_ARM) {
        xxemul_arm_state state;
        memset(&state, 0, sizeof(state));
        if (m->info.mode == XXEMUL_MODE_ARM_A64) {
            uint64_t sp;
            if (m->active) { /* called back while a frame of this library is live */
                xxemul_arm_state outer;
                if ((status = xxemul_get_arm_state(m->cpu, &outer)) != XXEMUL_STATUS_OK) return status;
                if (outer.sp < m->info.stack_address + 4096 || outer.sp > top) return XXEMUL_STATUS_ADDRESS_FAULT;
                top = (outer.sp - 256) & ~UINT64_C(15);
            }
            sp = (top - (count > 8 ? (count - 8) * 8 : 0)) & ~UINT64_C(15);
            state.pc = address;
            state.sp = sp;
            state.gpr[30] = m->sentinel;
            for (i = 0; i < count; ++i) {
                if (i < 8) state.gpr[i] = arguments[i].value;
                else if ((status = write_word(m, sp + (i - 8) * 8, arguments[i].value, 8)) != XXEMUL_STATUS_OK) return status;
            }
        } else {
            size_t slot = 0;
            uint64_t sp = top - NATIVE_ARGS * 8;
            /* Enter via A32 BX so exported Thumb addresses switch CPU mode. */
            state.pc = m->info.auxiliary_address + 0x10;
            state.gpr[12] = address;
            state.gpr[13] = sp;
            state.sp = sp;
            state.gpr[14] = m->sentinel;
            for (i = 0; i < count; ++i) {
                unsigned part, parts = arguments[i].wide ? 2 : 1;
                if (parts == 2 && (slot & 1)) ++slot;
                for (part = 0; part < parts; ++part, ++slot) {
                    uint32_t value = (uint32_t)(arguments[i].value >> (part * 32));
                    if (slot < 4) state.gpr[slot] = value;
                    else if ((status = write_word(m, sp + (slot - 4) * 4, value, 4)) != XXEMUL_STATUS_OK) return status;
                }
            }
        }
        return xxemul_set_arm_state(m->cpu, &state);
    } else {
        uint64_t sp;
        if (m->info.mode == XXEMUL_MODE_MIPS64 || m->info.mode == XXEMUL_MODE_MIPS64_BE) {
            xxemul_mips64_state state;
            memset(&state, 0, sizeof(state));
            sp = (top - (count > 8 ? (count - 8) * 8 : 0)) & ~UINT64_C(15);
            state.pc = address;
            state.gpr[29] = sp;
            state.gpr[31] = m->sentinel;
            state.gpr[25] = address; /* MIPS PIC code expects t9 to name its entry point. */
            for (i = 0; i < count; ++i) {
                if (i < 8) state.gpr[4 + i] = arguments[i].value;
                else if ((status = write_word(m, sp + 64 + (i - 8) * 8, arguments[i].value, 8)) != XXEMUL_STATUS_OK)
                    return status;
            }
            return xxemul_set_mips64_state(m->cpu, &state);
        } else {
            xxemul_mips_state state;
            size_t slot = 0;
            memset(&state, 0, sizeof(state));
            sp = (top - NATIVE_ARGS * 4) & ~UINT64_C(15);
            state.pc = (uint32_t)address;
            state.gpr[29] = (uint32_t)sp;
            state.gpr[31] = (uint32_t)m->sentinel;
            state.gpr[25] = (uint32_t)address;
            for (i = 0; i < count; ++i) {
                unsigned part, parts = arguments[i].wide ? 2 : 1;
                if (parts == 2 && (slot & 1)) ++slot;
                for (part = 0; part < parts; ++part, ++slot) {
                    uint32_t value = (uint32_t)(arguments[i].value >> (part * 32));
                    if (slot < 4) state.gpr[4 + slot] = value;
                    else if ((status = write_word(m, sp + 16 + (slot - 4) * 4, value, 4)) != XXEMUL_STATUS_OK)
                        return status;
                }
            }
            return xxemul_set_mips_state(m->cpu, &state);
        }
    }
}
static xxemul_status service_arguments(native_module *m, uint64_t values[4])
{
    unsigned i;
    if (m->info.arch == XXEMUL_ARCH_X86) {
        xxemul_x86_state s;
        static const unsigned regs[] = {XXEMUL_X86_RDI, XXEMUL_X86_RSI, XXEMUL_X86_RDX, XXEMUL_X86_RCX};
        xxemul_status status = xxemul_get_x86_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        for (i = 0; i < 4; ++i) {
            if (pointer_size(m) == 8) values[i] = s.gpr[regs[i]];
            else if ((status = read_word(m, s.gpr[XXEMUL_X86_RSP] + 4 + i * 4, &values[i], 4)) != XXEMUL_STATUS_OK) return status;
        }
    } else if (m->info.arch == XXEMUL_ARCH_ARM) {
        xxemul_arm_state s;
        xxemul_status status = xxemul_get_arm_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        for (i = 0; i < 4; ++i) values[i] = s.gpr[i];
    } else if (m->info.mode == XXEMUL_MODE_MIPS64 || m->info.mode == XXEMUL_MODE_MIPS64_BE) {
        xxemul_mips64_state s;
        xxemul_status status = xxemul_get_mips64_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        for (i = 0; i < 4; ++i) values[i] = s.gpr[4 + i];
    } else {
        xxemul_mips_state s;
        xxemul_status status = xxemul_get_mips_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        for (i = 0; i < 4; ++i) values[i] = s.gpr[4 + i];
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status service_result(native_module *m, uint64_t pc, uint64_t result)
{
    if (m->info.arch == XXEMUL_ARCH_X86) {
        xxemul_x86_state s;
        xxemul_status status = xxemul_get_x86_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        s.gpr[XXEMUL_X86_RAX] = result;
        s.ip = pc + 4;
        return xxemul_set_x86_state(m->cpu, &s);
    } else if (m->info.arch == XXEMUL_ARCH_ARM) {
        xxemul_arm_state s;
        xxemul_status status = xxemul_get_arm_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        s.gpr[0] = result;
        s.pc = pc + 4;
        return xxemul_set_arm_state(m->cpu, &s);
    } else if (m->info.mode == XXEMUL_MODE_MIPS64 || m->info.mode == XXEMUL_MODE_MIPS64_BE) {
        xxemul_mips64_state s;
        xxemul_status status = xxemul_get_mips64_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        s.gpr[2] = result;
        s.pc = pc + 4;
        return xxemul_set_mips64_state(m->cpu, &s);
    } else {
        xxemul_mips_state s;
        xxemul_status status = xxemul_get_mips_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) return status;
        s.gpr[2] = (uint32_t)result;
        s.pc = (uint32_t)(pc + 4);
        return xxemul_set_mips_state(m->cpu, &s);
    }
}
static int supported_version(uint64_t version)
{
    return version == 0x10001 || version == 0x10002 || version == 0x10004 || version == 0x10006;
}
/* ---- JNI functions of an AArch64 library ---------------------------------- *
 * References are DEX heap handles, jclass is a Class object and jmethodID is a
 * DEX method index plus one. Handles stay valid, so reference bookkeeping has
 * nothing to do. */
static const char jni_types[] = "LZBCSIJFD";
static xxemul_status jni_text(native_module *m, uint64_t at, char *out, size_t capacity)
{
    size_t i;
    for (i = 0; i < capacity; ++i) {
        xxemul_status status = xxemul_read_memory(m->cpu, at + i, out + i, 1);
        if (status != XXEMUL_STATUS_OK) return status;
        if (!out[i]) return XXEMUL_STATUS_OK;
    }
    return XXEMUL_STATUS_LIMIT_REACHED;
}
static xxemul_status jni_find_method(native_module *m, const uint64_t a[8], int is_static, uint64_t *value)
{
    char name[256], prototype[1024];
    const xxemul_dex_program *program = xxemul_dex_vm_program(m->host->vm);
    const char *type = xxemul_dex_vm_class_descriptor(m->host->vm, (uint32_t)a[1]);
    size_t i, found = SIZE_MAX;
    xxemul_status status;
    if (!type) return XXEMUL_STATUS_ADDRESS_FAULT;
    if ((status = jni_text(m, a[2], name, sizeof(name))) != XXEMUL_STATUS_OK || (status = jni_text(m, a[3], prototype, sizeof(prototype))) != XXEMUL_STATUS_OK) return status;
    if (!is_static) found = xxemul_dex_vm_find_virtual_method(m->host->vm, type, name, prototype);
    for (i = 0; found == SIZE_MAX && i < xxemul_dex_method_count(program); ++i) {
        const xxemul_dex_method_info *method = xxemul_dex_method_info_at(program, i);
        if (method->is_defined && !!(method->access_flags & 8u) == is_static && !strcmp(method->class_descriptor, type) && !strcmp(method->name, name) &&
            !strcmp(method->prototype, prototype))
            found = i;
    }
    if (found == SIZE_MAX) {
        char message[1400];
        snprintf(message, sizeof(message), "%s->%s%s", type, name, prototype);
        return xxemul_dex_vm_throw_new(m->host->vm, "Ljava/lang/NoSuchMethodError;", message);
    }
    *value = found + 1;
    return XXEMUL_STATUS_OK;
}
static xxemul_status jni_call_method(native_module *m, const uint64_t a[8], int is_static, int form, uint64_t *value)
{
    const xxemul_dex_program *program = xxemul_dex_vm_program(m->host->vm);
    const xxemul_dex_method_info *method;
    uint32_t words[2 + 2 * NATIVE_ARGS];
    size_t count = 0, index = (size_t)a[2] - 1, first = is_static ? 0 : 1;
    xxemul_dex_value result;
    xxemul_status status;
    if (!a[2] || a[2] > xxemul_dex_method_count(program)) return XXEMUL_STATUS_ADDRESS_FAULT;
    method = xxemul_dex_method_info_at(program, index);
    if (!!(method->access_flags & 8u) != is_static) return XXEMUL_STATUS_ADDRESS_FAULT;
    if (!is_static) {
        const char *type = xxemul_dex_vm_object_type(m->host->vm, (uint32_t)a[1]);
        size_t target;
        if (!type) return XXEMUL_STATUS_ADDRESS_FAULT;
        words[0] = (uint32_t)a[1];
        if (!(method->access_flags & 2u) && (target = xxemul_dex_vm_find_virtual_method(m->host->vm, type, method->name, method->prototype)) != SIZE_MAX) index = target;
    }
    status = native_libc_words(m->libc, m->cpu, method->prototype, form, 3, a[3], words + first, sizeof(words) / sizeof(*words) - first, &count);
    if (status != XXEMUL_STATUS_OK) return status;
    status = xxemul_dex_vm_call(m->host->vm, index, words, count + first, &result);
    *value = result.value;
    return status;
}
static xxemul_status jni_array_region(native_module *m, const uint64_t a[8], char type, int write)
{
    xxemul_dex_vm *vm = m->host->vm;
    const char *descriptor = xxemul_dex_vm_object_type(vm, (uint32_t)a[1]);
    int32_t start = (int32_t)a[2], count = (int32_t)a[3];
    size_t length, width = strchr("ZB", type) ? 1 : strchr("CS", type) ? 2 : strchr("IF", type) ? 4 : 8, done;
    uint8_t buffer[4096];
    xxemul_status status;
    if (!descriptor || descriptor[0] != '[' || descriptor[1] != type || descriptor[2]) return XXEMUL_STATUS_ADDRESS_FAULT;
    if ((status = xxemul_dex_vm_array_length(vm, (uint32_t)a[1], &length)) != XXEMUL_STATUS_OK) return status;
    if (start < 0 || count < 0 || (size_t)start > length || (size_t)count > length - (size_t)start)
        return xxemul_dex_vm_throw_new(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "JNI array region");
    for (done = 0; done < (size_t)count;) {
        size_t chunk = sizeof(buffer) / width;
        if (chunk > (size_t)count - done) chunk = (size_t)count - done;
        if (write) {
            if ((status = xxemul_read_memory(m->cpu, a[4] + done * width, buffer, chunk * width)) != XXEMUL_STATUS_OK) return status;
            status = xxemul_dex_vm_write_array(vm, (uint32_t)a[1], (size_t)start + done, buffer, chunk);
        } else {
            if ((status = xxemul_dex_vm_read_array(vm, (uint32_t)a[1], (size_t)start + done, buffer, chunk)) != XXEMUL_STATUS_OK) return status;
            status = xxemul_write_memory(m->cpu, a[4] + done * width, buffer, chunk * width);
        }
        if (status != XXEMUL_STATUS_OK) return status;
        done += chunk;
    }
    return XXEMUL_STATUS_OK;
}
static xxemul_status run_jni(native_module *m, unsigned slot, int *handled)
{
    xxemul_dex_vm *vm = m->host->vm;
    xxemul_arm_state s;
    uint64_t value = 0;
    uint32_t reference = 0;
    char text[1024];
    int floating = 0; /* the result is in v0: 1 float, 2 double */
    xxemul_status status = xxemul_get_arm_state(m->cpu, &s);
    const uint64_t *a = s.gpr;
    *handled = 0;
    if (status != XXEMUL_STATUS_OK || !vm || a[0] != m->jni) return status;
    *handled = 1;
    if (slot == 6) { /* FindClass */
        size_t length;
        if ((status = jni_text(m, a[1], text + 1, sizeof(text) - 2)) != XXEMUL_STATUS_OK) return status;
        length = strlen(text + 1);
        if (text[1] != '[') {
            text[0] = 'L';
            text[length + 1] = ';';
            text[length + 2] = 0;
        }
        status = xxemul_dex_vm_class_object(vm, text[1] == '[' ? text + 1 : text, &reference);
        value = reference;
    } else if (slot == 14) { /* ThrowNew */
        const char *type = xxemul_dex_vm_class_descriptor(vm, (uint32_t)a[1]);
        if (!type) return XXEMUL_STATUS_ADDRESS_FAULT;
        text[0] = 0;
        if (a[2]) {
            size_t i;
            for (i = 0; i + 1 < sizeof(text); ++i) {
                if ((status = xxemul_read_memory(m->cpu, a[2] + i, text + i, 1)) != XXEMUL_STATUS_OK) return status;
                if (!text[i]) break;
            }
            text[i] = 0;
        }
        status = xxemul_dex_vm_throw_new(vm, type, a[2] ? text : NULL);
    } else if (slot == 13) xxemul_dex_vm_set_exception(vm, (uint32_t)a[1]); /* Throw */
    else if (slot == 15) value = xxemul_dex_vm_exception(vm);
    else if (slot == 17) xxemul_dex_vm_set_exception(vm, 0);
    else if (slot == 19 || slot == 20 || slot == 22 || slot == 23 || slot == 26) value = slot == 20 ? a[1] : 0; /* local frames, Delete*Ref */
    else if (slot == 21 || slot == 25) value = a[1]; /* New*Ref */
    else if (slot == 24) value = (uint32_t)a[1] == (uint32_t)a[2];
    else if (slot == 31) { /* GetObjectClass */
        const char *type = xxemul_dex_vm_object_type(vm, (uint32_t)a[1]);
        if (!type) return XXEMUL_STATUS_ADDRESS_FAULT;
        status = xxemul_dex_vm_class_object(vm, type, &reference);
        value = reference;
    } else if (slot == 33 || slot == 113) status = jni_find_method(m, a, slot == 113, &value);
    else if ((slot >= 34 && slot <= 63) || (slot >= 114 && slot <= 143)) { /* Call[Static]<Type>Method, V, A */
        int is_static = slot >= 114;
        unsigned kind = (slot - (is_static ? 114 : 34)) / 3;
        status = jni_call_method(m, a, is_static, (int)((slot - (is_static ? 114 : 34)) % 3), &value);
        if (kind < 9 && jni_types[kind] == 'F') floating = 1;
        else if (kind < 9 && jni_types[kind] == 'D') floating = 2;
    } else if (slot == 167) { /* NewStringUTF */
        if (a[1]) {
            if ((status = jni_text(m, a[1], text, sizeof(text))) != XXEMUL_STATUS_OK) return status;
            status = xxemul_dex_vm_new_string(vm, text, &reference);
            value = reference;
        }
    } else if (slot == 171) { /* GetArrayLength */
        size_t length;
        status = xxemul_dex_vm_array_length(vm, (uint32_t)a[1], &length);
        value = length;
    } else if (slot >= 175 && slot <= 182) { /* New<Type>Array */
        char descriptor[3] = {'[', jni_types[slot - 174], 0};
        if ((int32_t)a[1] < 0) status = xxemul_dex_vm_throw_new(vm, "Ljava/lang/NegativeArraySizeException;", NULL);
        else status = xxemul_dex_vm_new_array(vm, descriptor, (size_t)(uint32_t)a[1], &reference);
        value = reference;
    } else if (slot >= 199 && slot <= 214) status = jni_array_region(m, a, jni_types[(slot - 199) % 8 + 1], slot >= 207);
    else if (slot == 228) value = xxemul_dex_vm_exception(vm) != 0;
    else *handled = 0;
    if (status != XXEMUL_STATUS_OK) xapkemul_host_log(&m->host->output, 2, "[native ELF] JNI function %u failed: %s\n", slot, xxemul_status_string(status));
    if (status != XXEMUL_STATUS_OK || !*handled) return status;
    if (floating) {
        memset(s.v[0], 0, 16);
        memcpy(s.v[0], &value, floating == 1 ? 4 : 8);
    } else s.gpr[0] = value;
    s.pc = s.gpr[30];
    return xxemul_set_arm_state(m->cpu, &s);
}
static xxemul_status run_service(native_module *m, uint64_t pc, int *handled)
{
    uint64_t a[4] = {0}, value = 0, base = m->info.auxiliary_address;
    const char *name = NULL;
    size_t i;
    xxemul_status status;
    *handled = 0;
    if (pc < base || pc >= base + NATIVE_A64_HEAP) return XXEMUL_STATUS_OK;
    if (m->libc) {
        i = (size_t)(pc - base - NATIVE_A64_THUNKS) / 16;
        if (native_libc_owns(m->libc, pc)) {
            *handled = 1;
            return native_libc_call(m->libc, m->cpu, -1);
        }
        if (pc >= base + NATIVE_A64_THUNKS && i < m->import_count && pc == m->imports[i].address) {
            if (m->imports[i].service >= 0) {
                *handled = 1;
                return native_libc_call(m->libc, m->cpu, m->imports[i].service);
            }
        } else if (pc >= base + 0x800 && pc < base + 0x800 + NATIVE_JNI_SLOTS * 16 && !((pc - base - 0x800) % 16) && pc != base + 0x800 + 4 * 16) {
            status = run_jni(m, (unsigned)((pc - base - 0x800) / 16), handled);
            if (status != XXEMUL_STATUS_OK || *handled) return status;
        }
    }
    for (i = 0; i < m->import_count; ++i)
        if (pc == m->imports[i].address) name = m->imports[i].name;
    if (!name && !(pc >= base + 0x800 && pc < base + 0x800 + NATIVE_JNI_SLOTS * 16 && !((pc - base - 0x800) % 16)) &&
        !(pc >= base + 0x2030 && pc < base + 0x2080 && !((pc - base - 0x2000) % 16)))
        return XXEMUL_STATUS_OK;
    *handled = 1;
    if ((status = service_arguments(m, a)) != XXEMUL_STATUS_OK) return status;
    if (!name) {
        if (pc == base + 0x800 + 4 * 16 && a[0] == m->jni) value = 0x10006; /* GetVersion */
        else if (pc == base + 0x2000 + 6 * 16 && a[0] == m->java_vm) { /* GetEnv */ value = supported_version((uint32_t)a[2]) ? 0 : (uint32_t)-3;
            if ((status = write_word(m, a[1], value ? 0 : m->jni, pointer_size(m))) != XXEMUL_STATUS_OK) return status;
        } else {
            xapkemul_host_log(&m->host->output, 2, "[native ELF] unsupported JNI interface slot at 0x%" PRIx64 "\n", pc);
            return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        }
    } else if (!strcmp(name, "malloc")) {
        uint64_t available = m->info.auxiliary_size - 0x10000;
        if (a[0] && a[0] <= available - m->heap_used) {
            size_t used = (size_t)a[0];
            value = base + 0x10000 + m->heap_used;
            if (used > SIZE_MAX - 15 || ((used + 15) & ~(size_t)15) > available - m->heap_used) value = 0;
            else m->heap_used += (used + 15) & ~(size_t)15;
        }
    } else if (!strcmp(name, "free")) {
        /* Bounded arena; storage is reclaimed when the guest module unloads. */
        if (a[0] && (a[0] < base + 0x10000 || a[0] >= base + 0x10000 + m->heap_used)) return XXEMUL_STATUS_ADDRESS_FAULT;
    } else if (!strcmp(name, "memcmp")) {
        uint8_t left[4096], right[4096];
        uint64_t offset = 0;
        if (a[2] > NATIVE_LIMIT || a[0] > UINT64_MAX - a[2] || a[1] > UINT64_MAX - a[2]) return XXEMUL_STATUS_ADDRESS_FAULT;
        while (offset < a[2]) {
            size_t chunk = a[2] - offset > sizeof(left) ? sizeof(left) : (size_t)(a[2] - offset);
            if ((status = xxemul_read_memory(m->cpu, a[0] + offset, left, chunk)) != XXEMUL_STATUS_OK ||
                (status = xxemul_read_memory(m->cpu, a[1] + offset, right, chunk)) != XXEMUL_STATUS_OK)
                return status;
            for (i = 0; i < chunk; ++i)
                if (left[i] != right[i]) {
                    value = (uint32_t)((int)left[i] - (int)right[i]);
                    break;
                }
            if (value) break;
            offset += chunk;
        }
    } else if (!strcmp(name, "memcpy") || !strcmp(name, "__memcpy_chk") || !strcmp(name, "memset") || !strcmp(name, "__aeabi_memcpy") ||
               !strcmp(name, "__aeabi_memclr")) {
        uint8_t buffer[4096];
        uint64_t offset = 0;
        int fill = !strcmp(name, "memset");
        if (!strcmp(name, "__aeabi_memclr")) {
            fill = 1;
            a[2] = a[1];
            a[1] = 0;
        }
        if (a[2] > NATIVE_LIMIT || a[0] > UINT64_MAX - a[2] || (!fill && a[1] > UINT64_MAX - a[2])) return XXEMUL_STATUS_ADDRESS_FAULT;
        if (!strcmp(name, "__memcpy_chk") && a[2] > a[3]) return XXEMUL_STATUS_ADDRESS_FAULT;
        if (fill) memset(buffer, (int)(uint8_t)a[1], sizeof(buffer));
        while (offset < a[2]) {
            size_t chunk = a[2] - offset > sizeof(buffer) ? sizeof(buffer) : (size_t)(a[2] - offset);
            if (!fill && (status = xxemul_read_memory(m->cpu, a[1] + offset, buffer, chunk)) != XXEMUL_STATUS_OK) return status;
            if ((status = xxemul_write_memory(m->cpu, a[0] + offset, buffer, chunk)) != XXEMUL_STATUS_OK) return status;
            offset += chunk;
        }
        value = a[0];
    } else {
        /* Destructors/stack failures cannot be replaced by successful no-ops. */
        xapkemul_host_log(&m->host->output, 2, "[native ELF] unsupported Android service call: %s\n", name);
        return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    }
    return service_result(m, pc, value);
}
static xxemul_status native_call(xapkemul_native_host *host, native_module *m, uint64_t address, const native_argument *args, size_t count, int wide_return,
                                 uint64_t *value)
{
    uint64_t start = host->steps, slice = 0, limit = host->max_steps;
    xxemul_arm_state outer;
    int fast = m->libc && !host->trace_fn && !host->trace;
    xxemul_status status = XXEMUL_STATUS_OK;
    if (m->libc) limit = host->yield ? UINT64_MAX : start + NATIVE_A64_STEPS;
    if (m->active) {
        if (!m->libc) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        status = xxemul_get_arm_state(m->cpu, &outer);
    }
    if (status == XXEMUL_STATUS_OK) status = prepare_call(m, address, args, count);
    ++m->active;
    while (status == XXEMUL_STATUS_OK) {
        uint64_t pc;
        int handled = 0;
        status = xxemul_get_current_address(m->cpu, &pc);
        if (status != XXEMUL_STATUS_OK || pc == m->sentinel) break;
        if (host->steps >= limit) {
            status = XXEMUL_STATUS_LIMIT_REACHED;
            break;
        }
        if (host->trace_fn) {
            host->trace_fn(host->trace_context, m->cpu);
        } else if (host->trace) {
            char text[512];
            xxemul_format_current(m->cpu, text, sizeof(text));
            xapkemul_host_log(&host->output, 1, "[native trace] 0x%" PRIx64 " %s\n", pc, text);
        }
        status = run_service(m, pc, &handled);
        if (status == XXEMUL_STATUS_OK && !handled && fast) {
            /* Service entries and the return address hold zero words, which do
             * not decode, so the CPU stops there with the pc in place. */
            uint64_t budget = limit - host->steps, executed = 0;
            if (budget > NATIVE_SLICE) budget = NATIVE_SLICE;
            status = xxemul_run(m->cpu, budget, &executed);
            host->steps += executed;
            slice += executed;
            if (status == XXEMUL_STATUS_LIMIT_REACHED && executed) status = XXEMUL_STATUS_OK;
            else if (status != XXEMUL_STATUS_OK) {
                uint64_t entry = pc; /* progress into the service page is a call, not a fault */
                if (xxemul_get_current_address(m->cpu, &pc) == XXEMUL_STATUS_OK && pc != entry && pc >= m->sentinel && pc < m->sentinel + NATIVE_A64_HEAP)
                    status = XXEMUL_STATUS_OK;
                else
                    xapkemul_host_log(&host->output, 2, "[native ELF] stopped at %s+0x%" PRIx64 ": %s\n", m->name, pc - m->info.load_bias, xxemul_status_string(status));
            }
            if (status == XXEMUL_STATUS_OK && host->yield && slice >= NATIVE_SLICE) {
                slice = 0;
                status = host->yield(host->yield_context);
            }
        } else {
            if (status == XXEMUL_STATUS_OK && !handled) status = xxemul_step(m->cpu, NULL);
            ++host->steps;
        }
        if (status != XXEMUL_STATUS_OK) xapkemul_host_log(&host->output, 2, "[native ELF] %s at 0x%" PRIx64 "\n", xxemul_status_string(status), pc);
    }
    --m->active;
    xapkemul_host_log(&host->output, 1, "[native ELF] instructions: %" PRIu64 "\n", host->steps - start);
    if (status != XXEMUL_STATUS_OK) {
        m->ready = 0;
        return status;
    }
    if (m->info.arch == XXEMUL_ARCH_X86) {
        xxemul_x86_state s;
        status = xxemul_get_x86_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) {
            m->ready = 0;
            return status;
        }
        *value = s.gpr[XXEMUL_X86_RAX];
        if (pointer_size(m) == 4) *value = (uint32_t)*value | (wide_return ? (uint64_t)(uint32_t)s.gpr[XXEMUL_X86_RDX] << 32 : 0);
    } else if (m->info.arch == XXEMUL_ARCH_ARM) {
        xxemul_arm_state s;
        status = xxemul_get_arm_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) {
            m->ready = 0;
            return status;
        }
        *value = s.gpr[0];
        if (pointer_size(m) == 4) *value = (uint32_t)*value | (wide_return ? (uint64_t)(uint32_t)s.gpr[1] << 32 : 0);
        if (m->active) status = xxemul_set_arm_state(m->cpu, &outer);
    } else if (m->info.mode == XXEMUL_MODE_MIPS64 || m->info.mode == XXEMUL_MODE_MIPS64_BE) {
        xxemul_mips64_state s;
        status = xxemul_get_mips64_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) {
            m->ready = 0;
            return status;
        }
        *value = s.gpr[2];
        (void)wide_return; /* n64 returns jlong in the single 64-bit v0 register. */
    } else {
        xxemul_mips_state s;
        status = xxemul_get_mips_state(m->cpu, &s);
        if (status != XXEMUL_STATUS_OK) {
            m->ready = 0;
            return status;
        }
        *value = s.gpr[2];
        if (wide_return) *value = (uint32_t)s.gpr[2] | ((uint64_t)s.gpr[3] << 32);
    }
    return status;
}

xapkemul_native_host *xapkemul_native_host_create(const char *apk_path, const char *abi, uint64_t max_steps, int trace, xxemul_status *status)
{
    xapkemul_native_host *host;
    if (status) *status = XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!apk_path || !max_steps) return NULL;
    if (abi) {
        size_t i;
        for (i = 0; i < sizeof(native_abis) / sizeof(*native_abis); ++i)
            if (!strcmp(abi, native_abis[i])) break;
        if (i == sizeof(native_abis) / sizeof(*native_abis)) return NULL;
        abi = native_abis[i];
    }
    host = (xapkemul_native_host *)calloc(1, sizeof(*host));
    if (!host) {
        if (status) *status = XXEMUL_STATUS_OUT_OF_MEMORY;
        return NULL;
    }
    host->device = xx_io_file_open(apk_path, "rb");
    if (!host->device) {
        free(host);
        if (status) *status = XXEMUL_STATUS_IO_ERROR;
        return NULL;
    }
    xx_apk_init(&host->apk, host->device, 0);
    host->abi = abi;
    host->max_steps = max_steps;
    host->trace = trace;
    if (status) *status = XXEMUL_STATUS_OK;
    return host;
}
void xapkemul_native_host_destroy(xapkemul_native_host *host)
{
    size_t i;
    if (!host) return;
    for (i = 0; i < host->module_count; ++i) {
        native_libc_destroy(host->modules[i].libc);
        xxemul_elf_shared_destroy(host->modules[i].elf);
    }
    xx_apk_destroy(&host->apk);
    xx_io_close(host->device);
    free(host);
}

static xxemul_status select_abi(xapkemul_native_host *host)
{
    size_t i, j;
    if (!xx_apk_analyze_native_libraries(&host->apk, NULL)) {
        xapkemul_host_log(&host->output, 2, "[native ELF] cannot read APK native library inventory\n");
        return XXEMUL_STATUS_INVALID_IMAGE;
    }
    for (i = 0; i < sizeof(native_abis) / sizeof(*native_abis); ++i)
        for (j = 0; j < xx_apk_get_native_abi_count(&host->apk); ++j)
            if (!strcmp(native_abis[i], xx_apk_get_native_abi(&host->apk, j))) {
                host->abi = native_abis[i];
                return XXEMUL_STATUS_OK;
            }
    xapkemul_host_log(&host->output, 2, "[native ELF] APK has no supported Android ABI\n");
    return XXEMUL_STATUS_UNSUPPORTED_IMAGE;
}

xxemul_status xapkemul_native_host_load(xapkemul_native_host *host, const char *name)
{
    native_module *m;
    xxemul_elf_shared_config config = {0};
    xxemul_elf_result loaded;
    uint8_t *bytes = NULL;
    size_t size = 0, i;
    uint64_t address, value;
    char filename[264];
    xxemul_status status;
    if (!host || !name || !*name || strlen(name) > 249) return XXEMUL_STATUS_INVALID_ARGUMENT;
    for (i = 0; name[i]; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return XXEMUL_STATUS_INVALID_ARGUMENT;
    }
    if (!host->abi && (status = select_abi(host)) != XXEMUL_STATUS_OK) return status;
    for (i = 0; i < host->module_count; ++i)
        if (!strcmp(host->modules[i].name, name)) {
            if (!host->modules[i].ready) return XXEMUL_STATUS_INVALID_IMAGE;
            xapkemul_host_log(&host->output, 1, "[native ELF] cached %s: ABI %s\n", name, host->abi);
            return XXEMUL_STATUS_OK;
        }
    if (host->module_count == NATIVE_LIBRARIES) return XXEMUL_STATUS_LIMIT_REACHED;
    (void)snprintf(filename, sizeof(filename), "lib%s.so", name);
    if (!xx_apk_read_native_library(&host->apk, host->abi, filename, NATIVE_LIMIT, &bytes, &size, NULL)) {
        xapkemul_host_log(&host->output, 2, "[native ELF] cannot extract lib/%s/%s (missing, corrupt or too large)\n", host->abi, filename);
        return XXEMUL_STATUS_INVALID_IMAGE;
    }
    m = &host->modules[host->module_count];
    m->host = host;
    strcpy(m->name, name);
    config.import_resolver = resolve_import;
    config.import_context = m;
    config.max_memory_bytes = NATIVE_LIMIT;
    if (!strcmp(host->abi, "arm64-v8a")) {
        config.max_memory_bytes = NATIVE_A64_MEMORY;
        config.auxiliary_bytes = NATIVE_A64_AUXILIARY;
        config.stack_bytes = NATIVE_A64_STACK;
    }
    m->elf = xxemul_elf_shared_create(bytes, size, &config, &loaded);
    xx_mem_free(bytes);
    if (!m->elf) {
        xapkemul_host_log(&host->output, 2, "[native ELF] %s: %s\n", name, loaded.diagnostic);
        memset(m, 0, sizeof(*m));
        return loaded.status;
    }
    m->cpu = xxemul_elf_shared_emulator(m->elf);
    m->info = *xxemul_elf_shared_get_info(m->elf);
    ++host->module_count;
    if ((!strcmp(host->abi, "x86_64") && m->info.mode != XXEMUL_MODE_X86_64) || (!strcmp(host->abi, "x86") && m->info.mode != XXEMUL_MODE_X86_32) ||
        (!strcmp(host->abi, "arm64-v8a") && m->info.mode != XXEMUL_MODE_ARM_A64) || (!strcmp(host->abi, "armeabi-v7a") && m->info.mode != XXEMUL_MODE_ARM_A32) ||
        (!strcmp(host->abi, "mips") && m->info.mode != XXEMUL_MODE_MIPS32) || (!strcmp(host->abi, "mips64") && m->info.mode != XXEMUL_MODE_MIPS64))
        return XXEMUL_STATUS_INVALID_IMAGE;
    if ((status = prepare_jni(m)) != XXEMUL_STATUS_OK) return status;
    if (m->info.mode == XXEMUL_MODE_ARM_A64) {
        uint64_t base = m->info.auxiliary_address;
        m->libc = native_libc_create(&host->output, m->info.load_bias, base + NATIVE_A64_DATA, base + 0x5100, base + NATIVE_A64_HEAP,
                                     m->info.auxiliary_size - NATIVE_A64_HEAP);
        if (!m->libc) return XXEMUL_STATUS_OUT_OF_MEMORY;
        if ((status = native_libc_prepare(m->libc, m->cpu)) != XXEMUL_STATUS_OK) return status;
    }
    xapkemul_host_log(&host->output, 1, "[native ELF] loaded %s: ABI %s; image 0x%" PRIx64 "; relocations %u; imports %u\n", name, host->abi,
                     m->info.image_address, (unsigned)loaded.relocations, (unsigned)loaded.imports);
    for (i = 0; i < xxemul_elf_shared_initializer_count(m->elf); ++i) {
        if ((status = xxemul_elf_shared_initializer_at(m->elf, i, &address)) != XXEMUL_STATUS_OK ||
            (status = native_call(host, m, address, NULL, 0, 0, &value)) != XXEMUL_STATUS_OK)
            return status;
    }
    xapkemul_host_log(&host->output, 1, "[native ELF] constructors: %zu\n", xxemul_elf_shared_initializer_count(m->elf));
    status = xxemul_elf_shared_find_export(m->elf, "JNI_OnLoad", &address);
    if (status == XXEMUL_STATUS_OK) {
        native_argument arguments[2] = {{0, 0}, {0, 0}};
        arguments[0].value = m->java_vm;
        if ((status = native_call(host, m, address, arguments, 2, 0, &value)) != XXEMUL_STATUS_OK) return status;
        if (!supported_version((uint32_t)value)) {
            xapkemul_host_log(&host->output, 2, "[native ELF] unsupported JNI_OnLoad version 0x%" PRIx32 "\n", (uint32_t)value);
            return XXEMUL_STATUS_UNSUPPORTED_IMAGE;
        }
        xapkemul_host_log(&host->output, 1, "[native ELF] JNI_OnLoad: 0x%" PRIx32 "\n", (uint32_t)value);
    } else if (status == XXEMUL_STATUS_ADDRESS_FAULT) xapkemul_host_log(&host->output, 1, "[native ELF] JNI_OnLoad: absent\n");
    else return status;
    m->ready = 1;
    return XXEMUL_STATUS_OK;
}

/* JNI names encode UTF-16 code units; DEX strings use modified UTF-8. */
static int mangle(char *output, size_t capacity, size_t *used, const char *text, size_t length)
{
    size_t i;
    for (i = 0; i < length; ++i) {
        unsigned c = (unsigned char)text[i];
        char encoded[8];
        const char *part = encoded;
        size_t size;
        if (c >= 0xc0 && c <= 0xdf && i + 1 < length && ((unsigned char)text[i + 1] & 0xc0) == 0x80) {
            c = ((c & 31) << 6) | ((unsigned char)text[++i] & 63);
        } else if (c >= 0xe0 && c <= 0xef && i + 2 < length && ((unsigned char)text[i + 1] & 0xc0) == 0x80 && ((unsigned char)text[i + 2] & 0xc0) == 0x80) {
            unsigned high = (unsigned char)text[++i] & 63;
            c = ((c & 15) << 12) | (high << 6) | ((unsigned char)text[++i] & 63);
        } else if (c >= 0x80) return 0;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            encoded[0] = (char)c;
            encoded[1] = 0;
        } else if (c == '/') part = "_";
        else if (c == '_') part = "_1";
        else if (c == ';') part = "_2";
        else if (c == '[') part = "_3";
        else (void)snprintf(encoded, sizeof(encoded), "_0%04x", c);
        size = strlen(part);
        if (size >= capacity - *used) return 0;
        memcpy(output + *used, part, size);
        *used += size;
        output[*used] = 0;
    }
    return 1;
}
static const char *descriptor_end(const char *p, int allow_void)
{
    int array = 0;
    while (*p == '[') {
        array = 1;
        ++p;
    }
    if (*p == 'L') {
        const char *end = strchr(p + 1, ';');
        return end && end != p + 1 ? end + 1 : NULL;
    }
    if (*p && (strchr("ZBCSIJFD", *p) || (*p == 'V' && allow_void && !array))) return p + 1;
    return NULL;
}
xxemul_status xapkemul_native_host_invoke(xapkemul_native_host *host, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                          xxemul_dex_value *result)
{
    char name[2048] = "Java_";
    native_argument args[NATIVE_ARGS];
    const char *p = method->prototype, *end = strchr(p, ')');
    uint64_t address = 0, value = 0;
    size_t used = 5, class_size = strlen(method->class_descriptor), n = 2, w = 0, i;
    native_module *m = NULL;
    xxemul_status status;
    if (!host || !(method->access_flags & 0x100u)) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    host->vm = vm;
    if (!end || class_size < 3 || method->class_descriptor[0] != 'L' || method->class_descriptor[class_size - 1] != ';') return XXEMUL_STATUS_INVALID_ARGUMENT;
    if (*p != '(') return XXEMUL_STATUS_INVALID_ARGUMENT;
    for (p = method->prototype + 1; p < end;) {
        p = descriptor_end(p, 0);
        if (!p || p > end) return XXEMUL_STATUS_INVALID_ARGUMENT;
    }
    p = descriptor_end(end + 1, 1);
    if (!p || *p) return XXEMUL_STATUS_INVALID_ARGUMENT;
    p = method->prototype;
    if (!mangle(name, sizeof(name), &used, method->class_descriptor + 1, class_size - 2) || !mangle(name, sizeof(name), &used, "/", 1) ||
        !mangle(name, sizeof(name), &used, method->name, strlen(method->name)))
        return XXEMUL_STATUS_LIMIT_REACHED;
    for (i = 0; i < host->module_count; ++i)
        if (host->modules[i].ready && xxemul_elf_shared_find_export(host->modules[i].elf, name, &address) == XXEMUL_STATUS_OK) {
            m = &host->modules[i];
            break;
        }
    if (!m) {
        if (used + 2 >= sizeof(name)) return XXEMUL_STATUS_LIMIT_REACHED;
        name[used++] = '_';
        name[used++] = '_';
        name[used] = 0;
        if (!mangle(name, sizeof(name), &used, p + 1, (size_t)(end - p - 1))) return XXEMUL_STATUS_LIMIT_REACHED;
        for (i = 0; i < host->module_count; ++i)
            if (host->modules[i].ready && xxemul_elf_shared_find_export(host->modules[i].elf, name, &address) == XXEMUL_STATUS_OK) {
                m = &host->modules[i];
                break;
            }
    }
    if (!m) {
        xapkemul_host_log(&host->output, 2, "[native ELF] native method unresolved: %s\n", method->selector);
        return XXEMUL_STATUS_ADDRESS_FAULT;
    }
    memset(args, 0, sizeof(args));
    args[0].value = m->jni;
    if (method->access_flags & 8u) {
        uint32_t reference = 0;
        status = xxemul_dex_vm_new_object(vm, "Ljava/lang/Class;", &reference);
        if (status != XXEMUL_STATUS_OK) return status;
        args[1].value = reference;
    } else {
        int matches = 0;
        if (!count) return XXEMUL_STATUS_INVALID_ARGUMENT;
        status = xxemul_dex_vm_is_instance(vm, words[0], method->class_descriptor, &matches);
        if (status != XXEMUL_STATUS_OK) return status;
        if (!matches) return XXEMUL_STATUS_ADDRESS_FAULT;
        args[1].value = words[w++];
    }
    for (++p; p < end; ++p) {
        char type = *p;
        if (n == NATIVE_ARGS || w == count) return XXEMUL_STATUS_INVALID_ARGUMENT;
        args[n].value = words[w++];
        if (type == 'J') {
            if (w == count) return XXEMUL_STATUS_INVALID_ARGUMENT;
            args[n].wide = 1;
            args[n].value |= (uint64_t)words[w++] << 32;
        } else if (type == 'L' || type == '[') {
            const char *start = p;
            char descriptor[1024];
            size_t length;
            while (*p == '[' && p < end) ++p;
            if (*p == 'L') {
                while (p < end && *p != ';') ++p;
            }
            if (p == end) return XXEMUL_STATUS_INVALID_ARGUMENT;
            length = (size_t)(p - start) + 1;
            if (length >= sizeof(descriptor)) return XXEMUL_STATUS_LIMIT_REACHED;
            memcpy(descriptor, start, length);
            descriptor[length] = 0;
            if (args[n].value) {
                int matches = 0;
                status = xxemul_dex_vm_is_instance(vm, (uint32_t)args[n].value, descriptor, &matches);
                if (status != XXEMUL_STATUS_OK) return status;
                if (!matches) return XXEMUL_STATUS_ADDRESS_FAULT;
            }
        } else if (!strchr("IZBCS", type)) {
            xapkemul_host_log(&host->output, 2, "[native ELF] unsupported native parameter: %c\n", type);
            return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        }
        if (type == 'B') args[n].value = (uint32_t)(int32_t)(int8_t)args[n].value;
        else if (type == 'S') args[n].value = (uint32_t)(int32_t)(int16_t)args[n].value;
        else if (type == 'C') args[n].value = (uint16_t)args[n].value;
        else if (type == 'Z') args[n].value = (uint8_t)args[n].value;
        ++n;
    }
    if (w != count || !strchr("VJIZBCSL[", end[1])) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
    xapkemul_host_log(&host->output, 1, "[native ELF] invoke %s at 0x%" PRIx64 "\n", name, address);
    status = native_call(host, m, address, args, n, end[1] == 'J', &value);
    if (status != XXEMUL_STATUS_OK) return status;
    if (xxemul_dex_vm_exception(vm)) value = 0;
    if (end[1] == 'B') value = (uint32_t)(int32_t)(int8_t)value;
    else if (end[1] == 'S') value = (uint32_t)(int32_t)(int16_t)value;
    else if (end[1] == 'C') value = (uint16_t)value;
    else if (end[1] == 'Z') value = (uint8_t)value;
    else if ((end[1] == 'L' || end[1] == '[') && value) {
        int matches = 0;
        if (value > UINT32_MAX) return XXEMUL_STATUS_ADDRESS_FAULT;
        status = xxemul_dex_vm_is_instance(vm, (uint32_t)value, end + 1, &matches);
        if (status != XXEMUL_STATUS_OK) return status;
        if (!matches) return XXEMUL_STATUS_ADDRESS_FAULT;
    }
    result->kind = end[1] == 'V'                      ? XXEMUL_DEX_VALUE_VOID
                   : end[1] == 'J'                    ? XXEMUL_DEX_VALUE_WIDE
                   : (end[1] == 'L' || end[1] == '[') ? XXEMUL_DEX_VALUE_OBJECT
                                                      : XXEMUL_DEX_VALUE_WORD;
    result->value = result->kind == XXEMUL_DEX_VALUE_VOID ? 0 : result->kind == XXEMUL_DEX_VALUE_WIDE ? value : (uint32_t)value;
    return XXEMUL_STATUS_OK;
}
