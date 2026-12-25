/* SQUID host stub (MIT): heap_caps_* map to the C heap on the host. */
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM   (1u << 10)
#define MALLOC_CAP_8BIT     (1u << 2)
#define MALLOC_CAP_INTERNAL (1u << 11)
#define MALLOC_CAP_DMA      (1u << 3)
static inline void* heap_caps_malloc(size_t size, unsigned caps) { (void)caps; return malloc(size); }
static inline void heap_caps_free(void* p) { free(p); }
