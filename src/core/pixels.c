/*
 * SQUID: row-level pixel kernels, portable reference versions.
 * See kernels.h for the contracts. Keep these simple and obviously
 * correct: they are what faster versions are tested against.
 * SPDX-License-Identifier: MIT
 */
#include "kernels.h"
#include "squid/squid_pixels.h"

bool squid_build_transition_row(const uint8_t* target_row, const uint8_t* glass_row,
                              uint8_t* transition_row, int width) {
    uint8_t changed_bits = 0;
    for (int pixel_index = 0; pixel_index < width; pixel_index++) {
        uint8_t target_level = squid_level_get(target_row, pixel_index);
        uint8_t current_level = squid_level_get(glass_row, pixel_index);
        changed_bits |= (uint8_t)(target_level ^ current_level);
        transition_row[pixel_index] = squid_transition_index(target_level, current_level);
    }
    return changed_bits != 0;
}

void squid_phase_lookup_build(squid_phase_lookup_t* lookup, const squid_waveform_phases_t* phases,
                            int phase_index) {
    for (int target_level = 0; target_level < SQUID_LEVEL_COUNT; target_level++) {
        for (int current_level = 0; current_level < SQUID_LEVEL_COUNT; current_level++) {
            uint8_t transition_index =
                squid_transition_index((uint8_t)target_level, (uint8_t)current_level);
            lookup->drive_code[transition_index] = squid_waveform_drive_code(
                phases, phase_index, (uint8_t)current_level, (uint8_t)target_level);
        }
    }
}

/* The drive code for one pixel, applying the differential-update rule. */
static uint8_t drive_code_for_pixel(const squid_phase_lookup_t* lookup, uint8_t transition_index,
                                    bool hold_unchanged_pixels) {
    bool unchanged = squid_transition_target(transition_index) ==
                     squid_transition_current(transition_index);
    if (hold_unchanged_pixels && unchanged) return SQUID_DRIVE_HOLD;
    return lookup->drive_code[transition_index];
}

bool squid_render_drive_row(const squid_phase_lookup_t* lookup, const uint8_t* transition_row,
                          uint8_t* drive_row, int width, squid_code_packing_t packing,
                          bool hold_unchanged_pixels) {
    uint8_t any_drive_bits = 0;
    int output_byte_count = width / 4;
    for (int byte_index = 0; byte_index < output_byte_count; byte_index++) {
        uint8_t packed_codes = 0;
        for (int position_in_byte = 0; position_in_byte < 4; position_in_byte++) {
            int pixel_index = byte_index * 4 + position_in_byte;
            uint8_t drive_code = drive_code_for_pixel(lookup, transition_row[pixel_index],
                                                      hold_unchanged_pixels);
            packed_codes |= (uint8_t)(drive_code << squid_drive_code_shift(pixel_index, packing));
        }
        drive_row[byte_index] = packed_codes;
        any_drive_bits |= packed_codes;
    }
    return any_drive_bits != 0;
}

void squid_expand_1bit_row(const uint8_t* source_row, uint8_t* destination_row, int width,
                         bool first_pixel_in_msb, bool set_bit_is_white) {
    for (int pixel_index = 0; pixel_index < width; pixel_index++) {
        int bit_in_byte = first_pixel_in_msb ? 7 - (pixel_index % 8) : (pixel_index % 8);
        bool bit_is_set = ((source_row[pixel_index / 8] >> bit_in_byte) & 1) != 0;
        bool is_white = set_bit_is_white ? bit_is_set : !bit_is_set;
        squid_level_set(destination_row, pixel_index, is_white ? SQUID_LEVEL_WHITE : SQUID_LEVEL_BLACK);
    }
}
