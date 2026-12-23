/* Host stub, see README.md. */
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_INTERNAL 0
#define MALLOC_CAP_8BIT 0
#define heap_caps_calloc(count, size, caps) calloc((count), (size))
#define heap_caps_free free
