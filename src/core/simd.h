/** @file
 * SQUID: the assembly kernels in src/arch. Internal to the library.
 *
 * Every chip's folder in src/arch defines the functions declared here, with
 * the same names and contracts. simd.c wraps them for the rest of the library.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif

/* The chips with a folder in src/arch. Other chips use the plain C kernels,
 * even if they have a vector unit. */
#if (defined(CONFIG_IDF_TARGET_ESP32S3) && CONFIG_IDF_TARGET_ESP32S3) || \
    (defined(CONFIG_IDF_TARGET_ESP32S31) && CONFIG_IDF_TARGET_ESP32S31)
#define SQUID_HAS_SIMD_KERNELS 1
#else
#define SQUID_HAS_SIMD_KERNELS 0
#endif

/* Build with SQUID_USE_SIMD=0 to use the plain C kernels on every chip. */
#ifndef SQUID_USE_SIMD
#define SQUID_USE_SIMD SQUID_HAS_SIMD_KERNELS
#endif

#if defined(ESP_PLATFORM) && SQUID_USE_SIMD && !SQUID_HAS_SIMD_KERNELS
#error "SQUID_USE_SIMD is set, but src/arch has no kernels for this chip"
#endif

#ifndef __ASSEMBLER__
#include <stdint.h>

/*
 * The kernels work on block_count blocks of 32 pixels (at least one). They
 * load and store aligned data only: pointers must be 16-byte aligned, and
 * drive_row 8-byte aligned. Never call them from an interrupt handler.
 */

/** 32 transition bytes -> 8 bytes of drive codes, per block. gather_tables:
 * squid_phase_tables_t.gather_entry, the four tables one after the other. */
void squid_simd_render_transitions(const uint32_t* gather_tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count);

/** 16 bytes of each 4-bit image -> 32 transition bytes, per block.
 * nibble_masks: {0x0F0F0F0F, 0xF0F0F0F0}. */
void squid_simd_build_transitions(const uint8_t* target, const uint8_t* glass, uint8_t* transitions,
                                  int block_count, const uint32_t* nibble_masks);
#endif
