#pragma once
#include <stdint.h>

/* Boot the SWEETXNU payload staged at payload (len bytes); returns only on error. */
const char *loader_boot_payload(uintptr_t payload, uint64_t len);
