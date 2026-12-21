/* SPDX-License-Identifier: MIT */
#include <xxemul/xxemul_dex.h>
#include <xxemul/xxemul_dex_runtime.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "test_dex_string:%d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(int argc, char **argv)
{
    xxemul_status status;
    xxemul_dex_vm_config config = {0};
    char source[] = "persistent", large[2048];
    uint32_t first = 0, failed = 42, after = 0;
    CHECK(argc == 2);
    xxemul_dex_program *program = xxemul_dex_create_file(argv[1], &status);
    CHECK(program != NULL && status == XXEMUL_STATUS_OK);
    config.max_heap_bytes = 1024u;
    xxemul_dex_vm *vm = xxemul_dex_vm_create(program, &config, &status);
    CHECK(vm != NULL && status == XXEMUL_STATUS_OK);
    CHECK(xxemul_dex_vm_new_string(vm, source, &first) == XXEMUL_STATUS_OK && first != 0u);
    source[0] = 'X';
    CHECK(!strcmp(xxemul_dex_vm_get_string(vm, first), "persistent"));
    memset(large, 'a', sizeof(large) - 1u); large[sizeof(large) - 1u] = 0;
    CHECK(xxemul_dex_vm_new_string(vm, large, &failed) == XXEMUL_STATUS_LIMIT_REACHED && failed == 0u);
    CHECK(xxemul_dex_vm_new_string(vm, "after", &after) == XXEMUL_STATUS_OK);
    CHECK(!strcmp(xxemul_dex_vm_get_string(vm, first), "persistent"));
    CHECK(!strcmp(xxemul_dex_vm_get_string(vm, after), "after"));
    CHECK(xxemul_dex_vm_new_string(vm, NULL, &failed) == XXEMUL_STATUS_INVALID_ARGUMENT && failed == 0u);
    xxemul_dex_vm_destroy(vm); xxemul_dex_destroy(program); return 0;
}
