// ---------------------------------------------------------------------------
// heapstat.h - the heap numbers every readout and gate in the firmware uses.
//
// All three count INTERNAL RAM only. With PSRAM enabled, esp_get_free_heap_size()
// and the MALLOC_CAP_8BIT / MALLOC_CAP_DEFAULT queries also count the 8 MB
// PSRAM, so a gate asking "is there a 24 KB block?" would always say yes while
// a plain malloc(), which never goes to PSRAM, still fails. Without PSRAM these
// return exactly what the old calls did, so logged numbers stay comparable.
// ---------------------------------------------------------------------------
#pragma once
#include <stddef.h>
#include "esp_heap_caps.h"

#define HEAP_INT_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

static inline size_t heap_int_free(void)     { return heap_caps_get_free_size(HEAP_INT_CAPS); }
static inline size_t heap_int_largest(void)  { return heap_caps_get_largest_free_block(HEAP_INT_CAPS); }
static inline size_t heap_int_lowwater(void) { return heap_caps_get_minimum_free_size(HEAP_INT_CAPS); }
