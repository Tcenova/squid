/** @file
 * squid: row-level pixel kernels.
 *
 * These portable C functions are the reference implementations. The vector
 * kernels (ESP32-S31 PIE: render_vector.c, analysis_vector.c) must produce
 * byte-identical output, and the unit tests compare against these.
 *
 * Per update, a row goes through two steps:
 *   1. squid_build_transition_row: target row + glass row (both 4-bit) ->
 *      one transition index per pixel
 *   2. squid_render_drive_row, once per planned frame: transition indices ->
 *      packed 2-bit drive codes, using that frame's phase lookup table
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"
#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Write one transition index per pixel (see squid_transition_index()).
 * target_row and glass_row are 4-bit rows of `width` pixels; transition_row
 * receives `width` bytes.
 * Returns true if any pixel's target level differs from its current level.
 */
bool squid_build_transition_row(const uint8_t* target_row, const uint8_t* glass_row,
                              uint8_t* transition_row, int width);

/** One phase of a waveform, unpacked: the drive code for each transition index. */
typedef struct {
    uint8_t drive_code[256]; /**< SQUID_DRIVE_* code, indexed by transition index */
} squid_phase_lookup_t;

/** Unpacks phase `phase_index` of `phases` into `lookup`. */
void squid_phase_lookup_build(squid_phase_lookup_t* lookup, const squid_waveform_phases_t* phases,
                            int phase_index);

/**
 * Render `width` pixels of drive codes for one frame.
 * transition_row: one transition index per pixel (from squid_build_transition_row).
 * drive_row:      receives width / 4 bytes, packed as `packing` says.
 * hold_unchanged_pixels: when true, a pixel whose target equals its current
 *   level gets SQUID_DRIVE_HOLD whatever the table says (a differential update);
 *   when false every pixel follows the table (a full update).
 * `width` must be a multiple of 4. Returns true if any code is not HOLD.
 */
bool squid_render_drive_row(const squid_phase_lookup_t* lookup, const uint8_t* transition_row,
                          uint8_t* drive_row, int width, squid_code_packing_t packing,
                          bool hold_unchanged_pixels);

/**
 * Expand a 1-bit row to a 4-bit row (black -> SQUID_LEVEL_BLACK, white -> SQUID_LEVEL_WHITE).
 * first_pixel_in_msb: bit 7 of byte 0 is pixel 0 (otherwise bit 0 is).
 * set_bit_is_white:   a 1 bit is white (otherwise a 1 bit is black).
 */
void squid_expand_1bit_row(const uint8_t* source_row, uint8_t* destination_row, int width,
                         bool first_pixel_in_msb, bool set_bit_is_white);

/*
 * ---------------------------------------------------------------------------
 * Optimized portable kernel (src/core/render_fast.c)
 *
 * Same output as squid_build_transition_row + squid_render_drive_row, but works
 * on 8 pixels per step with 32-bit words and does all per-pixel decisions
 * through four small pre-shifted tables, so the inner loop is only loads,
 * masks and ORs. Requires a little-endian CPU (every ESP32 is).
 * ---------------------------------------------------------------------------
 */

/** Pixels handled per step of the optimized kernel; widths and area edges are
 * aligned to this. */
#define SQUID_RENDER_PIXEL_GROUP 8

/**
 * Tables for one phase, ready for squid_render_drive_row_fast().
 * shifted_code[position][transition] is the drive code already shifted to
 * where pixel `position` (0..3) of a 4-pixel group sits in an output byte.
 */
typedef struct {
    uint8_t shifted_code[4][256]; /**< [pixel position in the byte][transition index] */
    /** The same codes as 32-bit entries (code in the low byte), the layout the
     * vector kernel's gather load needs: one entry per 4 bytes. */
    uint32_t gather_entry[4][256];
    /** Transitions whose code is not HOLD in this phase (after the hold rule). */
    squid_transition_set_t driven_transitions;
    /** True when unchanged pixels (target == current) always get HOLD. */
    bool unchanged_pixels_hold;
} squid_phase_tables_t;

/**
 * Builds the tables for one phase from its lookup. `packing` places the codes
 * in the output byte; with `hold_unchanged_pixels`, unchanged pixels get HOLD
 * (see squid_render_drive_row()).
 */
void squid_phase_tables_build(squid_phase_tables_t* tables, const squid_phase_lookup_t* lookup,
                            squid_code_packing_t packing, bool hold_unchanged_pixels);

/**
 * Render `width` pixels straight from the target and glass rows (4-bit).
 * Alignment contract (checked by the engine, asserted nowhere here):
 *   width is a multiple of SQUID_RENDER_PIXEL_GROUP,
 *   target_row and glass_row are 4-byte aligned, drive_row is 2-byte aligned.
 * Returns true if any code is not HOLD.
 */
bool squid_render_drive_row_fast(const squid_phase_tables_t* tables, const uint8_t* target_row,
                               const uint8_t* glass_row, uint8_t* drive_row, int width);

/*
 * ---------------------------------------------------------------------------
 * Kernels that read a transition buffer (one transition index per pixel,
 * built once per update) instead of the target and glass rows.
 * ---------------------------------------------------------------------------
 */

/** Pixels per step of the vector kernel; its input must be 16-byte aligned
 * and its output 8-byte aligned. */
#define SQUID_VECTOR_PIXEL_BLOCK 32

/** Plain C: `width` pixels (multiple of 4) of transitions -> packed codes. */
void squid_render_transitions_scalar(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int width);

/**
 * Vector kernel (ESP32-S31 PIE, or its C model on the host): block_count
 * blocks of 32 pixels. `transitions` must be 16-byte aligned and `drive_row`
 * 8-byte aligned. Only call it when squid_vector_kernel_available() is true.
 */
void squid_render_transitions_vector(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count);

/**
 * Vector version of squid_build_transition_row (without its "any change"
 * result): block_count blocks of 32 pixels. All three pointers must be
 * 16-byte aligned. Without a vector unit it runs the plain C version.
 */
void squid_transitions_from_images_vector(const uint8_t* target, const uint8_t* glass,
                                        uint8_t* transitions, int block_count);

/** True when this build has a vector kernel: the real one on a chip with PIE,
 * or the C model in a host build made with SQUID_USE_PIE_MODEL. */
bool squid_vector_kernel_available(void);

/**
 * Render pixels [first_pixel, end_pixel) of one row (both multiples of 8)
 * from a transition row, using the vector kernel for the 32-pixel-aligned
 * middle when available and the plain C kernel for the edges.
 * transition_row must be 16-byte aligned, drive_row 8-byte aligned; both
 * point at pixel 0 of the row.
 */
void squid_render_transitions_span(const squid_phase_tables_t* tables, const uint8_t* transition_row,
                                 uint8_t* drive_row, int first_pixel, int end_pixel);

/** True when two transition sets share any transition. */
static inline bool squid_transition_sets_intersect(const squid_transition_set_t* first,
                                                 const squid_transition_set_t* second) {
    uint32_t shared_bits = 0;
    for (int word_index = 0; word_index < 8; word_index++) {
        shared_bits |= first->bits[word_index] & second->bits[word_index];
    }
    return shared_bits != 0;
}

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
