/* Host stub, see README.md: one task, 1 ms ticks. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(milliseconds) ((TickType_t)(milliseconds))
#define portMAX_DELAY UINT32_MAX
