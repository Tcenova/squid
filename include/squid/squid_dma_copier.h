/** @file
 * squid: a row copier (squid_row_copier_t) on the ESP32-S31's AXI GDMA, for
 * the engine's banded rendering (squid_engine_config_t.row_copier).
 *
 * It copies bands of the transition buffer (PSRAM) into a ring in internal
 * RAM while the CPU renders the band before. Built on ESP-IDF's
 * esp_async_memcpy, which writes the cached source back before each copy, so
 * the copy sees what the CPU wrote, and makes the destination safe to read.
 *
 * Alignment: with a burst of B bytes (burst_bytes below), source,
 * destination and size of every copy should be multiples of B; otherwise
 * esp_async_memcpy rejects the copy and the update ends with SQUID_ERR_IO. For
 * the engine that means: band_buffer aligned to B, and width a multiple of B
 * (1216 = 19 * 64, so B = 64 works for the tested 1216-pixel-wide panel).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/** A GDMA row copier. */
typedef struct squid_dma_copier squid_dma_copier_t;

/**
 * Creates the copier. `max_outstanding` is the most copies in flight at once
 * (the engine's band_slots; a copy past it is refused with SQUID_ERR_IO); `burst_bytes` the DMA burst (16, 32 or 64; 64 is
 * fastest). Returns SQUID_ERR_NO_MEM or SQUID_ERR_IO (no DMA channel) on failure.
 */
squid_err_t squid_dma_copier_create(int max_outstanding, int burst_bytes, squid_dma_copier_t** copier_out);

/** The interface to put in squid_engine_config_t.row_copier. Valid until destroy. */
const squid_row_copier_t* squid_dma_copier_interface(squid_dma_copier_t* copier);

/** Releases the DMA channel. NULL is allowed. */
void squid_dma_copier_destroy(squid_dma_copier_t* copier);

#ifdef __cplusplus
}
#endif
