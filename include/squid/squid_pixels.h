/** @file
 * squid: small helpers for 4-bit images and packed drive rows.
 *
 * For building target images (one pixel at a time, or from a 1-bit row) and,
 * in frame sinks, for reading the drive codes the engine sends.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Expand a 1-bit row to a 4-bit row (black -> SQUID_LEVEL_BLACK, white -> SQUID_LEVEL_WHITE).
 * first_pixel_in_msb: bit 7 of byte 0 is pixel 0 (otherwise bit 0 is).
 * set_bit_is_white:   a 1 bit is white (otherwise a 1 bit is black).
 */
void squid_expand_1bit_row(const uint8_t* source_row, uint8_t* destination_row, int width,
                         bool first_pixel_in_msb, bool set_bit_is_white);

/** Read one pixel's level from a 4-bit row. */
static inline uint8_t squid_level_get(const uint8_t* row, int pixel_index) {
    uint8_t pixel_pair = row[pixel_index >> 1];
    bool is_odd_pixel = (pixel_index & 1) != 0;
    return is_odd_pixel ? (uint8_t)(pixel_pair >> 4) : (uint8_t)(pixel_pair & 0x0F);
}

/** Write one pixel's level into a 4-bit row. */
static inline void squid_level_set(uint8_t* row, int pixel_index, uint8_t level) {
    uint8_t* pixel_pair = &row[pixel_index >> 1];
    bool is_odd_pixel = (pixel_index & 1) != 0;
    if (is_odd_pixel) {
        *pixel_pair = (uint8_t)((*pixel_pair & 0x0F) | ((level & 0x0F) << 4));
    } else {
        *pixel_pair = (uint8_t)((*pixel_pair & 0xF0) | (level & 0x0F));
    }
}

/** Bit position of a pixel's 2-bit code inside its byte of a packed drive row. */
static inline int squid_drive_code_shift(int pixel_index, squid_code_packing_t packing) {
    int position_in_byte = pixel_index & 3;
    return (packing == SQUID_PACKING_FIRST_PIXEL_LOW_BITS) ? 2 * position_in_byte
                                                         : 6 - 2 * position_in_byte;
}

/** Read one pixel's drive code from a packed drive row. */
static inline uint8_t squid_drive_code_get(const uint8_t* drive_row, int pixel_index,
                                         squid_code_packing_t packing) {
    int shift = squid_drive_code_shift(pixel_index, packing);
    return (uint8_t)((drive_row[pixel_index >> 2] >> shift) & 3);
}

#ifdef __cplusplus
}
#endif
