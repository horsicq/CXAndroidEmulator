#ifndef XAPKEMUL_NATIVE_HOST_H
#define XAPKEMUL_NATIVE_HOST_H
#include <xxemul/xxemul_dex_runtime.h>
typedef struct xapkemul_native_host xapkemul_native_host;
typedef struct xapkemul_host_output {
    xxemul_output_callback callback;
    void *context;
} xapkemul_host_output;

void xapkemul_host_log(const xapkemul_host_output *output, int stream, const char *format, ...);
/* Owns guest ELF CPUs, never executes the Android .so on the host OS. */
xapkemul_native_host *xapkemul_native_host_create(const char *apk_path, const char *abi, uint64_t max_steps, int trace, xxemul_status *status);
void xapkemul_native_host_set_output(xapkemul_native_host *host, xapkemul_host_output output);
/* Optional observer called with the guest CPU before each native instruction
 * (including service-call entry points). It replaces the built-in trace text
 * and must not run or modify the CPU. NULL removes it. */
typedef void (*xapkemul_native_trace_fn)(void *context, xxemul *cpu);
void xapkemul_native_host_set_trace(xapkemul_native_host *host, xapkemul_native_trace_fn trace, void *context);
/* Called between slices of a long-running AArch64 call, about every few million
 * instructions. A failure status stops the call. */
typedef xxemul_status (*xapkemul_native_yield_fn)(void *context);
void xapkemul_native_host_set_yield(xapkemul_native_host *host, xapkemul_native_yield_fn yield, void *context);
void xapkemul_native_host_destroy(xapkemul_native_host *host);
/* The VM that JNI calls act on; also set by each invoke. */
void xapkemul_native_host_set_vm(xapkemul_native_host *host, xxemul_dex_vm *vm);
xxemul_status xapkemul_native_host_load(xapkemul_native_host *host, const char *name);
xxemul_status xapkemul_native_host_invoke(xapkemul_native_host *host, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                          xxemul_dex_value *result);
#endif
