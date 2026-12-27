/* Bounded model of the bionic libc/libm/pthread imports of an AArch64 library. */
#ifndef XAPKEMUL_NATIVE_LIBC_H
#define XAPKEMUL_NATIVE_LIBC_H

#include <xxemul/xxemul_elf.h>
#include "native_host.h"

typedef struct native_libc native_libc;

/* Guest layout, relative to data: errno, TLS block, locale data, phdr info. */
#define NATIVE_LIBC_DATA_SIZE 0x4000u

/* Index of a known import, or -1. Known functions without a model still bind,
 * and stop the guest with their name if they are ever called. */
int native_libc_find(const char *name);

/* data: NATIVE_LIBC_DATA_SIZE zeroed guest bytes. files: guest address of __sF.
 * The heap range is owned by the model. */
native_libc *native_libc_create(const xapkemul_host_output *output, uint64_t load_bias, uint64_t data, uint64_t files, uint64_t heap, uint64_t heap_size);
void native_libc_destroy(native_libc *libc);
/* Fill the data block and point TPIDR_EL0 at the modelled thread block. */
xxemul_status native_libc_prepare(native_libc *libc, xxemul *cpu);
/* True for return addresses that the model itself planted. */
int native_libc_owns(const native_libc *libc, uint64_t pc);
/* Run import `index`, or a planted return address when index is negative. */
xxemul_status native_libc_call(native_libc *libc, xxemul *cpu, int index);

/* Java argument words of a JNI call: form 0 reads "..." after `fixed` integer
 * registers, 1 a va_list at `list`, 2 a jvalue array at `list`. */
xxemul_status native_libc_words(native_libc *libc, xxemul *cpu, const char *prototype, int form, unsigned fixed, uint64_t list, uint32_t *words,
                                size_t capacity, size_t *count);

#endif
