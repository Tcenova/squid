/* Host stub, see README.md. */
#pragma once
#include <stdlib.h>
#include <string.h>
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT 0
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_DMA 0
#define heap_caps_malloc(size, caps) malloc((size))
#define heap_caps_calloc(count, size, caps) calloc((count), (size))
#define heap_caps_aligned_alloc(alignment, size, caps) \
    ((void)(caps), aligned_alloc((alignment), ((size) + (alignment) - 1) / (alignment) * (alignment)))
#define heap_caps_aligned_calloc(alignment, count, size, caps) \
    memset(heap_caps_aligned_alloc((alignment), (count) * (size), (caps)), 0, (count) * (size))
#define heap_caps_free free
