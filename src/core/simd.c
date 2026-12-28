/*
 * SQUID: the vector kernels of kernels.h: the assembly in src/arch where the
 * chip has it, the plain C kernels elsewhere.
 *
 * SPDX-License-Identifier: MIT
 */
#include "simd.h"

#include "kernels.h"

#if defined(ESP_PLATFORM)
#include "esp_memory_utils.h"
#endif

bool squid_vector_kernel_available(void) {
    return SQUID_USE_SIMD;
}

bool squid_vector_kernel_can_access(const void* buffer) {
#if SQUID_USE_SIMD && defined(ESP_PLATFORM)
    /* The heap can hand out RTC (LP) RAM, which the vector unit cannot access. */
    if (esp_ptr_in_rtc_dram_fast(buffer)) return false;
#endif
    return SQUID_USE_SIMD && (uintptr_t)buffer % 16 == 0;
}

void squid_render_transitions_vector(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count) {
#if SQUID_USE_SIMD
    if (block_count > 0) {
        squid_simd_render_transitions(tables->gather_entry[0], transitions, drive_row, block_count);
    }
#else
    squid_render_transitions_scalar(tables, transitions, drive_row,
                                  block_count * SQUID_VECTOR_PIXEL_BLOCK);
#endif
}

void squid_transitions_from_images_vector(const uint8_t* target, const uint8_t* glass,
                                        uint8_t* transitions, int block_count) {
#if SQUID_USE_SIMD
    static const uint32_t nibble_masks[2] = {0x0F0F0F0Fu, 0xF0F0F0F0u};
    if (block_count > 0) {
        squid_simd_build_transitions(target, glass, transitions, block_count, nibble_masks);
    }
#else
    squid_build_transition_row(target, glass, transitions, block_count * SQUID_VECTOR_PIXEL_BLOCK);
#endif
}
