/* Explicit, bounded host services for headless Activity setup. */
#include "android_host.h"
#include "native_host.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define HOST_OBJECTS 256u
#define HOST_FILES 64u
#define HOST_BYTES (16u * 1024u * 1024u)
enum host_kind {
    HOST_ROOT,
    HOST_FILE,
    HOST_STREAM,
    HOST_DECODER
};
typedef struct host_file {
    char name[256];
    uint8_t *bytes;
    size_t size;
    int exists;
} host_file;
typedef struct host_object {
    uint32_t reference;
    enum host_kind kind;
    size_t file;
    FILE *stream;
    int closed;
} host_object;
struct xapkemul_android_host {
    xapkemul_native_host *native;
    xapkemul_host_output output;
    const char *entry_class;
    char *files_dir;
    host_object objects[HOST_OBJECTS];
    host_file files[HOST_FILES];
    size_t object_count, file_count, written;
    uint32_t root;
};

static int host_directory(const char *path)
{
#ifdef _WIN32
    struct _stat64 info;
    return !_stat64(path, &info) && (info.st_mode & _S_IFDIR);
#else
    struct stat info;
    return !stat(path, &info) && S_ISDIR(info.st_mode);
#endif
}
xapkemul_android_host *xapkemul_android_host_create(const char *files_dir, const char *entry_class, xxemul_status *status)
{
    xapkemul_android_host *host;
    if (status) *status = XXEMUL_STATUS_INVALID_ARGUMENT;
    if (!entry_class || (files_dir && (!*files_dir || strlen(files_dir) > 3000))) return NULL;
    if (files_dir && !host_directory(files_dir)) {
        if (status) *status = XXEMUL_STATUS_IO_ERROR;
        return NULL;
    }
    host = (xapkemul_android_host *)calloc(1, sizeof(*host));
    if (!host) {
        if (status) *status = XXEMUL_STATUS_OUT_OF_MEMORY;
        return NULL;
    }
    host->entry_class = entry_class;
    if (files_dir) {
        size_t size = strlen(files_dir) + 1;
        host->files_dir = (char *)malloc(size);
        if (!host->files_dir) {
            free(host);
            if (status) *status = XXEMUL_STATUS_OUT_OF_MEMORY;
            return NULL;
        }
        memcpy(host->files_dir, files_dir, size);
    }
    if (status) *status = XXEMUL_STATUS_OK;
    return host;
}
void xapkemul_android_host_set_output(xapkemul_android_host *host, xxemul_output_callback output, void *context)
{
    if (!host) return;
    host->output.callback = output;
    host->output.context = context;
    xapkemul_native_host_set_output(host->native, host->output);
}
xxemul_status xapkemul_android_host_configure_native(xapkemul_android_host *host, const char *apk_path, const char *abi, uint64_t max_steps, int trace)
{
    xxemul_status status;
    if (!host || host->native) return XXEMUL_STATUS_INVALID_ARGUMENT;
    host->native = xapkemul_native_host_create(apk_path, abi, max_steps, trace, &status);
    xapkemul_native_host_set_output(host->native, host->output);
    return status;
}
void xapkemul_android_host_set_native_trace(xapkemul_android_host *host, void (*trace)(void *context, xxemul *cpu), void *context)
{
    if (host && host->native) xapkemul_native_host_set_trace(host->native, trace, context);
}
void xapkemul_android_host_set_native_yield(xapkemul_android_host *host, xxemul_status (*yield)(void *context), void *context)
{
    if (host && host->native) xapkemul_native_host_set_yield(host->native, yield, context);
}
xxemul_status xapkemul_android_host_load_library(xapkemul_android_host *host, const char *name)
{
    return host && host->native ? xapkemul_native_host_load(host->native, name) : XXEMUL_STATUS_INVALID_ARGUMENT;
}
void xapkemul_android_host_destroy(xapkemul_android_host *host)
{
    size_t i;
    if (!host) return;
    for (i = 0; i < host->object_count; ++i)
        if (host->objects[i].stream) fclose(host->objects[i].stream);
    for (i = 0; i < host->file_count; ++i) free(host->files[i].bytes);
    xapkemul_native_host_destroy(host->native);
    free(host->files_dir);
    free(host);
}
static host_object *host_find(xapkemul_android_host *host, uint32_t reference)
{
    size_t i;
    for (i = 0; i < host->object_count; ++i)
        if (host->objects[i].reference == reference) return &host->objects[i];
    return NULL;
}
static host_object *host_add(xapkemul_android_host *host, uint32_t reference, enum host_kind kind)
{
    host_object *object;
    if (!reference || host_find(host, reference) || host->object_count == HOST_OBJECTS) return NULL;
    object = &host->objects[host->object_count++];
    object->reference = reference;
    object->kind = kind;
    return object;
}
static int host_leaf(const char *name)
{
    const unsigned char *p = (const unsigned char *)name;
    if (!name || !*name || strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) return 0;
    return 1;
}
static void host_path(const xapkemul_android_host *host, const host_file *file, char path[4096])
{
    (void)snprintf(path, 4096, "%s/%s", host->files_dir, file->name);
}
static int base64_digit(unsigned char byte)
{
    if (byte >= 'A' && byte <= 'Z') return byte - 'A';
    if (byte >= 'a' && byte <= 'z') return byte - 'a' + 26;
    if (byte >= '0' && byte <= '9') return byte - '0' + 52;
    if (byte == '+') return 62;
    if (byte == '/') return 63;
    return -1;
}
static xxemul_status host_decode(const xapkemul_android_host *host, xxemul_dex_vm *vm, const char *text, uint32_t *reference)
{
    size_t length, i, written = 0, digits = 0;
    unsigned bits = 0, buffer = 0;
    uint8_t *bytes;
    xxemul_status status;
    if (!text) return XXEMUL_STATUS_ADDRESS_FAULT;
    length = strlen(text);
    if (length > HOST_BYTES) return XXEMUL_STATUS_LIMIT_REACHED;
    bytes = (uint8_t *)malloc(length / 4 * 3 + 3);
    if (!bytes) return XXEMUL_STATUS_OUT_OF_MEMORY;
    for (i = 0; i < length && text[i] != '='; ++i) {
        int digit = base64_digit((unsigned char)text[i]);
        if (digit < 0) {
            free(bytes);
            return XXEMUL_STATUS_INVALID_ARGUMENT;
        }
        buffer = (buffer << 6) | (unsigned)digit;
        bits += 6;
        ++digits;
        if (bits >= 8) {
            bits -= 8;
            bytes[written++] = (uint8_t)(buffer >> bits);
        }
    }
    /* Java's basic alphabet accepts padded or unpadded final groups. */
    if (digits % 4 == 1 || (i != length && ((digits % 4 != 2 && digits % 4 != 3) || length % 4 || length - i != (digits % 4 == 2 ? 2u : 1u)))) {
        free(bytes);
        return XXEMUL_STATUS_INVALID_ARGUMENT;
    }
    for (; i < length; ++i)
        if (text[i] != '=') {
            free(bytes);
            return XXEMUL_STATUS_INVALID_ARGUMENT;
        }
    status = xxemul_dex_vm_new_byte_array(vm, bytes, written, reference);
    free(bytes);
    if (status == XXEMUL_STATUS_OK) xapkemul_host_log(&host->output, 1, "[android host] Base64 decoded: %zu bytes\n", written);
    return status;
}

int xapkemul_android_host_relationship(void *context, const char *source, const char *destination)
{
    (void)context;
    if (!strcmp(source, "Ljava/io/FileOutputStream;"))
        return !strcmp(destination, "Ljava/io/OutputStream;") || !strcmp(destination, "Ljava/io/Closeable;") || !strcmp(destination, "Ljava/io/Flushable;") ||
                       !strcmp(destination, "Ljava/lang/AutoCloseable;")
                   ? 1
                   : -1;
    if (!strcmp(source, "Landroid/app/Activity;"))
        return !strcmp(destination, "Landroid/content/Context;") || !strcmp(destination, "Landroid/content/ContextWrapper;") ||
                       !strcmp(destination, "Landroid/view/ContextThemeWrapper;")
                   ? 1
                   : -1;
    return -1;
}
xxemul_status xapkemul_android_host_intercept(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                              xxemul_dex_value *result, bool *handled)
{
    xapkemul_android_host *host = (xapkemul_android_host *)context;
    int matches = 0;
    xxemul_status status;
    *handled = false;
    if (!host || !strcmp(method->class_descriptor, host->entry_class) ||
        !((!strcmp(method->name, "onCreate") && !strcmp(method->prototype, "(Landroid/os/Bundle;)V")) ||
          (!strcmp(method->name, "setContentView") && !strcmp(method->prototype, "(I)V"))))
        return XXEMUL_STATUS_OK;
    if (count != 2) return XXEMUL_STATUS_INVALID_ARGUMENT;
    status = xxemul_dex_vm_is_instance(vm, words[0], "Landroid/app/Activity;", &matches);
    if (status != XXEMUL_STATUS_OK) return status;
    if (!matches) return XXEMUL_STATUS_OK;
    *handled = true;
    result->kind = XXEMUL_DEX_VALUE_VOID;
    result->value = 0;
    if (!strcmp(method->name, "setContentView"))
        xapkemul_host_log(&host->output, 1, "[android host] modeled superclass/framework call: %s (layout 0x%08x)\n", method->selector, (unsigned)words[1]);
    else
        xapkemul_host_log(&host->output, 1, "[android host] modeled superclass/framework call: %s\n", method->selector);
    return XXEMUL_STATUS_OK;
}

xxemul_status xapkemul_android_host_invoke(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                           xxemul_dex_value *result)
{
    xapkemul_android_host *host = (xapkemul_android_host *)context;
    const char *selector = method->selector;
    host_object *object;
    xxemul_status status;
    uint32_t reference = 0;
    if (!host) return XXEMUL_STATUS_INVALID_ARGUMENT;
    result->kind = XXEMUL_DEX_VALUE_VOID;
    result->value = 0;
    if (!strcmp(selector, "Ljava/lang/System;->loadLibrary(Ljava/lang/String;)V") && count == 1) {
        const char *name = xxemul_dex_vm_get_string(vm, words[0]);
        if (!name) return XXEMUL_STATUS_ADDRESS_FAULT;
        xapkemul_native_host_set_vm(host->native, vm);
        return xapkemul_android_host_load_library(host, name);
    }
    if (method->access_flags & 0x100u) return xapkemul_native_host_invoke(host->native, vm, method, words, count, result);
    if (!strcmp(selector, "Landroid/app/Activity;->getFilesDir()Ljava/io/File;") && count == 1) {
        if (!host->root) {
            status = xxemul_dex_vm_new_object(vm, "Ljava/io/File;", &reference);
            if (status != XXEMUL_STATUS_OK) return status;
            if (!host_add(host, reference, HOST_ROOT)) return XXEMUL_STATUS_LIMIT_REACHED;
            host->root = reference;
        }
        result->kind = XXEMUL_DEX_VALUE_OBJECT;
        result->value = host->root;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Ljava/io/File;-><init>(Ljava/io/File;Ljava/lang/String;)V") && count == 3) {
        const char *name = xxemul_dex_vm_get_string(vm, words[2]);
        size_t file;
        object = host_find(host, words[1]);
        if (!object || object->kind != HOST_ROOT || !host_leaf(name)) return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
        for (file = 0; file < host->file_count; ++file)
            if (!strcmp(host->files[file].name, name)) break;
        if (file == host->file_count) {
            if (file == HOST_FILES) return XXEMUL_STATUS_LIMIT_REACHED;
            strcpy(host->files[file].name, name);
            ++host->file_count;
        }
        object = host_add(host, words[0], HOST_FILE);
        if (!object) return XXEMUL_STATUS_LIMIT_REACHED;
        object->file = file;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Ljava/io/File;->exists()Z") && count == 1) {
        int exists;
        object = host_find(host, words[0]);
        if (!object || object->kind != HOST_FILE) return XXEMUL_STATUS_ADDRESS_FAULT;
        exists = host->files[object->file].exists;
        if (host->files_dir) {
            char path[4096];
#ifdef _WIN32
            struct _stat64 info;
            host_path(host, &host->files[object->file], path);
            if (!_stat64(path, &info)) exists = 1;
#else
            struct stat info;
            host_path(host, &host->files[object->file], path);
            if (!stat(path, &info)) exists = 1;
#endif
            else if (errno != ENOENT && errno != ENOTDIR) return XXEMUL_STATUS_IO_ERROR;
        }
        xapkemul_host_log(&host->output, 1, "[android host] exists %s: %s\n", host->files[object->file].name, exists ? "true" : "false");
        result->kind = XXEMUL_DEX_VALUE_WORD;
        result->value = (uint64_t)exists;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Ljava/util/Base64;->getDecoder()Ljava/util/Base64$Decoder;") && count == 0) {
        status = xxemul_dex_vm_new_object(vm, "Ljava/util/Base64$Decoder;", &reference);
        if (status != XXEMUL_STATUS_OK) return status;
        if (!host_add(host, reference, HOST_DECODER)) return XXEMUL_STATUS_LIMIT_REACHED;
        result->kind = XXEMUL_DEX_VALUE_OBJECT;
        result->value = reference;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Ljava/util/Base64$Decoder;->decode(Ljava/lang/String;)[B") && count == 2) {
        object = host_find(host, words[0]);
        if (!object || object->kind != HOST_DECODER) return XXEMUL_STATUS_ADDRESS_FAULT;
        status = host_decode(host, vm, xxemul_dex_vm_get_string(vm, words[1]), &reference);
        if (status == XXEMUL_STATUS_OK) {
            result->kind = XXEMUL_DEX_VALUE_OBJECT;
            result->value = reference;
        }
        return status;
    }
    if (!strcmp(selector, "Ljava/io/FileOutputStream;-><init>(Ljava/io/File;)V") && count == 2) {
        host_file *file;
        size_t file_index;
        object = host_find(host, words[1]);
        if (!object || object->kind != HOST_FILE) return XXEMUL_STATUS_ADDRESS_FAULT;
        file_index = object->file;
        file = &host->files[file_index];
        object = host_add(host, words[0], HOST_STREAM);
        if (!object) return XXEMUL_STATUS_LIMIT_REACHED;
        object->file = file_index;
        if (host->files_dir) {
            char path[4096];
            host_path(host, file, path);
            object->stream = fopen(path, "wb");
            if (!object->stream) return XXEMUL_STATUS_IO_ERROR;
        } else {
            free(file->bytes);
            file->bytes = NULL;
            file->size = 0;
        }
        file->exists = 1;
        return XXEMUL_STATUS_OK;
    }
    if (!strcmp(selector, "Ljava/io/FileOutputStream;->write([B)V") && count == 2) {
        host_file *file;
        size_t length, offset;
        object = host_find(host, words[0]);
        if (!object || object->kind != HOST_STREAM || object->closed) return XXEMUL_STATUS_ADDRESS_FAULT;
        status = xxemul_dex_vm_byte_array_length(vm, words[1], &length);
        if (status != XXEMUL_STATUS_OK) return status;
        if (length > HOST_BYTES - host->written) return XXEMUL_STATUS_LIMIT_REACHED;
        file = &host->files[object->file];
        if (host->files_dir) {
            uint8_t bytes[4096];
            for (offset = 0; offset < length; offset += sizeof(bytes)) {
                size_t amount = length - offset < sizeof(bytes) ? length - offset : sizeof(bytes);
                status = xxemul_dex_vm_read_byte_array(vm, words[1], offset, bytes, amount);
                if (status != XXEMUL_STATUS_OK) return status;
                if (fwrite(bytes, 1, amount, object->stream) != amount) return XXEMUL_STATUS_IO_ERROR;
            }
            if (fflush(object->stream)) return XXEMUL_STATUS_IO_ERROR;
        } else if (length) {
            uint8_t *grown = (uint8_t *)realloc(file->bytes, file->size + length);
            if (!grown) return XXEMUL_STATUS_OUT_OF_MEMORY;
            file->bytes = grown;
            status = xxemul_dex_vm_read_byte_array(vm, words[1], 0, file->bytes + file->size, length);
            if (status != XXEMUL_STATUS_OK) return status;
            file->size += length;
        }
        host->written += length;
        xapkemul_host_log(&host->output, 1, "[android host] write %s: %zu bytes%s\n", file->name, length, host->files_dir ? "" : " (in memory)");
        return XXEMUL_STATUS_OK;
    }
    if ((!strcmp(selector, "Ljava/io/Closeable;->close()V") || !strcmp(selector, "Ljava/io/FileOutputStream;->close()V")) && count == 1) {
        int error = 0;
        object = host_find(host, words[0]);
        if (!object || object->kind != HOST_STREAM) return XXEMUL_STATUS_ADDRESS_FAULT;
        if (object->stream) {
            error = fclose(object->stream);
            object->stream = NULL;
        }
        object->closed = 1;
        return error ? XXEMUL_STATUS_IO_ERROR : XXEMUL_STATUS_OK;
    }
    return XXEMUL_STATUS_UNSUPPORTED_INSTRUCTION;
}
