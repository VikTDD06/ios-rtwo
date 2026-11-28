#pragma once
#include <stdint.h>

/* Read a u32/u64 (cell-size agnostic) property of /chosen. Returns 0 if absent. */
int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);
/*
 * reg of the first /reserved-memory child whose node name contains `part`
 * (2 address + 2 size cells, as on SM8550). Returns 0 if absent.
 */
int fdt_reserved_reg(uintptr_t fdt, const char *part, uint64_t *base, uint64_t *size);
