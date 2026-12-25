/*
 * SQUID: optimized portable drive-code kernel (see kernels.h).
 *
 * How one step of 8 pixels works. A 4-bit row stores pixel 2k in the low
 * nibble and pixel 2k+1 in the high nibble of byte k. Loading 4 bytes as a
 * little-endian word gives 8 pixels:
 *
 *   target word  = [t1 t0] [t3 t2] [t5 t4] [t7 t6]     (byte 0 first)
 *   glass word   = [g1 g0] [g3 g2] [g5 g4] [g7 g6]
 *
 * Transition indices (target << 4 | current) for 4 pixels at once:
 *   even pixels 0,2,4,6 = (target & 0x0F0F0F0F) << 4 | (glass & 0x0F0F0F0F)
 *   odd  pixels 1,3,5,7 = (target & 0xF0F0F0F0)      | (glass >> 4 & 0x0F0F0F0F)
 *
 * Output byte 0 holds pixels 0..3 (even byte 0, odd byte 0, even byte 1,
 * odd byte 1); output byte 1 holds pixels 4..7. Each pixel's code comes from
 * the table for its position, already shifted, so a byte is four loads ORed.
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "kernels.h"
#include "squid/squid_pixels.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "SQUID's word-at-a-time kernel assumes a little-endian CPU (every ESP32 is)"
#endif

#define LOW_NIBBLES 0x0F0F0F0Fu
#define HIGH_NIBBLES 0xF0F0F0F0u

void squid_phase_tables_build(squid_phase_tables_t* tables, const squid_phase_lookup_t* lookup,
                            squid_code_packing_t packing, bool hold_unchanged_pixels) {
    squid_transition_set_clear(&tables->driven_transitions);
    tables->unchanged_pixels_hold = hold_unchanged_pixels;
    for (int transition = 0; transition < 256; transition++) {
        uint8_t transition_index = (uint8_t)transition;
        uint8_t drive_code = lookup->drive_code[transition_index];
        bool unchanged = squid_transition_target(transition_index) ==
                         squid_transition_current(transition_index);
        if (hold_unchanged_pixels && unchanged) drive_code = SQUID_DRIVE_HOLD;
        if (drive_code != SQUID_DRIVE_HOLD) {
            squid_transition_set_add(&tables->driven_transitions, transition_index);
        }
        for (int position = 0; position < 4; position++) {
            int shift = squid_drive_code_shift(position, packing);
            uint8_t shifted = (uint8_t)(drive_code << shift);
            tables->shifted_code[position][transition_index] = shifted;
            tables->gather_entry[position][transition_index] = shifted;
        }
    }
}

/* Aligned 32-bit load. memcpy keeps it legal C; with the alignment hint the
 * compiler emits a single load instruction. */
static inline uint32_t load_word(const uint8_t* aligned_bytes) {
    uint32_t value;
    memcpy(&value, __builtin_assume_aligned(aligned_bytes, 4), sizeof(value));
    return value;
}

/* Stores 2 bytes at an address the caller knows is 2-byte aligned. */
static inline void store_halfword(uint8_t* aligned_bytes, uint16_t value) {
    memcpy(__builtin_assume_aligned(aligned_bytes, 2), &value, sizeof(value));
}

bool squid_render_drive_row_fast(const squid_phase_tables_t* tables, const uint8_t* target_row,
                               const uint8_t* glass_row, uint8_t* drive_row, int width) {
    const uint8_t* position0 = tables->shifted_code[0];
    const uint8_t* position1 = tables->shifted_code[1];
    const uint8_t* position2 = tables->shifted_code[2];
    const uint8_t* position3 = tables->shifted_code[3];
    const bool skip_unchanged_groups = tables->unchanged_pixels_hold;
    const int group_count = width / SQUID_RENDER_PIXEL_GROUP;
    uint32_t any_drive_bits = 0;

    for (int group = 0; group < group_count; group++) {
        uint32_t target_word = load_word(target_row + 4 * group);
        uint32_t glass_word = load_word(glass_row + 4 * group);
        uint16_t packed_codes = 0;

        /* With the hold rule, 8 unchanged pixels always render to zero. */
        if (!(skip_unchanged_groups && target_word == glass_word)) {
            uint32_t even_transitions = ((target_word & LOW_NIBBLES) << 4) | (glass_word & LOW_NIBBLES);
            uint32_t odd_transitions = (target_word & HIGH_NIBBLES) | ((glass_word >> 4) & LOW_NIBBLES);

            uint8_t first_byte = (uint8_t)(position0[even_transitions & 0xFF] |
                                           position1[odd_transitions & 0xFF] |
                                           position2[(even_transitions >> 8) & 0xFF] |
                                           position3[(odd_transitions >> 8) & 0xFF]);
            uint8_t second_byte = (uint8_t)(position0[(even_transitions >> 16) & 0xFF] |
                                            position1[(odd_transitions >> 16) & 0xFF] |
                                            position2[even_transitions >> 24] |
                                            position3[odd_transitions >> 24]);
            packed_codes = (uint16_t)(first_byte | (second_byte << 8));
        }
        store_halfword(drive_row + 2 * group, packed_codes);
        any_drive_bits |= packed_codes;
    }
    return any_drive_bits != 0;
}

void squid_render_transitions_scalar(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int width) {
    const uint8_t* position0 = tables->shifted_code[0];
    const uint8_t* position1 = tables->shifted_code[1];
    const uint8_t* position2 = tables->shifted_code[2];
    const uint8_t* position3 = tables->shifted_code[3];
    const int output_byte_count = width / 4;
    for (int byte_index = 0; byte_index < output_byte_count; byte_index++) {
        const uint8_t* four_pixels = transitions + 4 * byte_index;
        drive_row[byte_index] = (uint8_t)(position0[four_pixels[0]] | position1[four_pixels[1]] |
                                          position2[four_pixels[2]] | position3[four_pixels[3]]);
    }
}

void squid_render_transitions_span(const squid_phase_tables_t* tables, const uint8_t* transition_row,
                                 uint8_t* drive_row, int first_pixel, int end_pixel) {
    int vector_start = first_pixel;
    int vector_end = first_pixel;
    if (squid_vector_kernel_available()) {
        vector_start = (first_pixel + SQUID_VECTOR_PIXEL_BLOCK - 1) / SQUID_VECTOR_PIXEL_BLOCK *
                       SQUID_VECTOR_PIXEL_BLOCK;
        vector_end = end_pixel / SQUID_VECTOR_PIXEL_BLOCK * SQUID_VECTOR_PIXEL_BLOCK;
        if (vector_end < vector_start) vector_end = vector_start = first_pixel;
    }
    if (vector_end > vector_start) {
        squid_render_transitions_scalar(tables, transition_row + first_pixel,
                                      drive_row + first_pixel / 4, vector_start - first_pixel);
        squid_render_transitions_vector(tables, transition_row + vector_start,
                                      drive_row + vector_start / 4,
                                      (vector_end - vector_start) / SQUID_VECTOR_PIXEL_BLOCK);
        squid_render_transitions_scalar(tables, transition_row + vector_end,
                                      drive_row + vector_end / 4, end_pixel - vector_end);
    } else {
        squid_render_transitions_scalar(tables, transition_row + first_pixel,
                                      drive_row + first_pixel / 4, end_pixel - first_pixel);
    }
}
