#ifndef XAPKEMUL_ANDROID_HOST_H
#define XAPKEMUL_ANDROID_HOST_H
#include <xxemul/xxemul_dex_runtime.h>
typedef struct xapkemul_android_host xapkemul_android_host;
/* NULL files_dir selects a bounded in-memory app filesystem. A supplied
 * directory must already exist; modeled File children are simple leaf names. */
xapkemul_android_host *xapkemul_android_host_create(const char *files_dir, const char *entry_class, xxemul_status *status);
/* Route diagnostics to streams 1 and 2, or pass NULL to use stdout/stderr. */
void xapkemul_android_host_set_output(xapkemul_android_host *host, xxemul_output_callback output, void *context);
/* NULL abi selects a supported ABI from the APK on the first library load. */
xxemul_status xapkemul_android_host_configure_native(xapkemul_android_host *host, const char *apk_path, const char *abi, uint64_t max_steps, int trace);
/* Forwards xapkemul_native_host_set_trace after configure_native; ignored without native support. */
void xapkemul_android_host_set_native_trace(xapkemul_android_host *host, void (*trace)(void *context, xxemul *cpu), void *context);
xxemul_status xapkemul_android_host_load_library(xapkemul_android_host *host, const char *name);
void xapkemul_android_host_set_native_yield(xapkemul_android_host *host, xxemul_status (*yield)(void *context), void *context);
void xapkemul_android_host_destroy(xapkemul_android_host *host);
xxemul_status xapkemul_android_host_invoke(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                           xxemul_dex_value *result);
xxemul_status xapkemul_android_host_intercept(void *context, xxemul_dex_vm *vm, const xxemul_dex_method_info *method, const uint32_t *words, size_t count,
                                              xxemul_dex_value *result, bool *handled);
int xapkemul_android_host_relationship(void *context, const char *source, const char *destination);
#endif
