/*
 * SQUID tests: the assembly kernels' functions (src/core/simd.h) in plain C.
 * They stop the test when called outside their contract, where the real ones
 * would read or write the wrong bytes.
 * SPDX-License-Identifier: MIT
 */
#include "simd.h"

#include <stdio.h>
#include <stdlib.h>

#include "kernels.h"

static void require(bool condition, const char* what) {
    if (condition) return;
    fprintf(stderr, "vector kernel called with %s\n", what);
    abort();
}

static bool is_aligned(const void* pointer, uintptr_t alignment) {
    return (uintptr_t)pointer % alignment == 0;
}

void squid_simd_render_transitions(const uint32_t* gather_tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count) {
    require(block_count > 0, "no blocks");
    require(is_aligned(transitions, 16), "misaligned transitions");
    require(is_aligned(drive_row, 8), "a misaligned drive row");
    for (int pixel_index = 0; pixel_index < block_count * SQUID_VECTOR_PIXEL_BLOCK; pixel_index++) {
        int position = pixel_index % 4;
        uint8_t code = (uint8_t)gather_tables[position * 256 + transitions[pixel_index]];
        uint8_t* output_byte = &drive_row[pixel_index / 4];
        *output_byte = position == 0 ? code : (uint8_t)(*output_byte | code);
    }
}

void squid_simd_build_transitions(const uint8_t* target, const uint8_t* glass, uint8_t* transitions,
                                  int block_count, const uint32_t* nibble_masks) {
    require(block_count > 0, "no blocks");
    require(is_aligned(target, 16) && is_aligned(glass, 16), "a misaligned image");
    require(is_aligned(transitions, 16), "misaligned transitions");
    require(nibble_masks[0] == 0x0F0F0F0Fu && nibble_masks[1] == 0xF0F0F0F0u, "wrong masks");
    squid_build_transition_row(target, glass, transitions, block_count * SQUID_VECTOR_PIXEL_BLOCK);
}
