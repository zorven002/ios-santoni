#ifndef SHIM_FDT_H
#define SHIM_FDT_H
#include <stdint.h>

struct fdt_mem_range {
	uint64_t base;
	uint64_t size;
};

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
int fdt_memory_ranges(uintptr_t fdt, struct fdt_mem_range *banks, int max_banks,
    int *n_banks, struct fdt_mem_range *resv, int max_resv, int *n_resv);

#endif
