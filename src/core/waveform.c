/*
 * squid: read access to waveform tables (see squid_waveform.h for the format).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_waveform.h"

#include "boards/common/display/epdiy/epd_internals.h"

/* Bytes per phase: 16 target levels x 16 current levels x 2 bits. */
#define PHASE_BYTES 64

/* The 64 packed bytes of one phase. */
static const uint8_t* phase_bytes(const EpdWaveformPhases* phases, int phase_index) {
    return phases->luts + (size_t)phase_index * PHASE_BYTES;
}

/* Decode one 2-bit entry of a phase (layout documented in squid_waveform.h). */
static uint8_t decode_drive_code(const uint8_t* bytes_of_phase, uint8_t transition_index) {
    uint8_t target_level = squid_transition_target(transition_index);
    uint8_t current_level = squid_transition_current(transition_index);
    uint8_t packed = bytes_of_phase[target_level * 4 + current_level / 4];
    int shift = 6 - 2 * (current_level % 4);
    return (uint8_t)((packed >> shift) & 3);
}

/*
 * Choose a temperature range: the one containing the temperature, or the
 * nearest one when the temperature is outside every range. Ranges are
 * half-open [min, max), except that the last range also includes its max.
 *
 * Note: epdiy's waveform_temp_range_index() advances while `min < temp`, which
 * lands one range too high (7 °C with ranges [0,5) [5,10) [10,15) picks
 * [10,15)). squid picks [5,10). Single-range tables, which is every Metalio
 * table, behave the same either way.
 */
static int choose_temperature_range(const EpdWaveform* waveform, int temperature_celsius) {
    int range_count = waveform->num_temp_ranges;
    if (range_count == 0) return -1;
    for (int range_index = 0; range_index < range_count; range_index++) {
        const EpdWaveformTempInterval* range = &waveform->temp_intervals[range_index];
        bool is_last_range = (range_index == range_count - 1);
        /* Below this range (and so above the previous one): this is the nearest. */
        if (temperature_celsius < range->min) return range_index;
        if (temperature_celsius < range->max) return range_index;
        if (is_last_range && temperature_celsius == range->max) return range_index;
    }
    return range_count - 1; /* above every range */
}

const squid_waveform_phases_t* squid_waveform_find_phases(const squid_waveform_t* waveform, int mode,
                                                      int temperature_celsius) {
    if (!waveform) return NULL;
    int range_index = choose_temperature_range(waveform, temperature_celsius);
    if (range_index < 0) return NULL;

    /* epdiy stores flags in the upper bits of a mode number; the table type is the low 6 bits. */
    uint8_t wanted_type = (uint8_t)(mode & 0x3F);

    for (int mode_index = 0; mode_index < waveform->num_modes; mode_index++) {
        const EpdWaveformMode* mode_entry = waveform->mode_data[mode_index];
        if (mode_entry->type != wanted_type) continue;

        /* A mode may cover fewer ranges than the waveform lists; use its last one. */
        int usable_range = range_index;
        if (usable_range >= mode_entry->temp_ranges) usable_range = mode_entry->temp_ranges - 1;
        if (usable_range < 0) return NULL;

        const EpdWaveformPhases* phases = mode_entry->range_data[usable_range];
        bool table_is_usable = phases && phases->luts && phases->phases > 0;
        return table_is_usable ? phases : NULL;
    }
    return NULL;
}

int squid_waveform_phase_count(const squid_waveform_phases_t* phases) {
    return phases ? phases->phases : 0;
}

int squid_waveform_phase_time(const squid_waveform_phases_t* phases, int phase_index) {
    if (!phases || !phases->phase_times) return -1;
    if (phase_index < 0 || phase_index >= phases->phases) return -1;
    return phases->phase_times[phase_index];
}

uint8_t squid_waveform_drive_code(const squid_waveform_phases_t* phases, int phase_index,
                                uint8_t current_level, uint8_t target_level) {
    return decode_drive_code(phase_bytes(phases, phase_index),
                             squid_transition_index(target_level, current_level));
}

bool squid_waveform_phases_drive_alike(const squid_waveform_phases_t* phases, int first_phase,
                                     int second_phase, const squid_transition_set_t* transitions) {
    if (first_phase == second_phase) return true;
    if (squid_waveform_phase_time(phases, first_phase) !=
        squid_waveform_phase_time(phases, second_phase)) {
        return false;
    }
    const uint8_t* first_bytes = phase_bytes(phases, first_phase);
    const uint8_t* second_bytes = phase_bytes(phases, second_phase);

    if (!transitions) {
        for (int byte_index = 0; byte_index < PHASE_BYTES; byte_index++) {
            if (first_bytes[byte_index] != second_bytes[byte_index]) return false;
        }
        return true;
    }
    for (int transition = 0; transition < 256; transition++) {
        uint8_t transition_index = (uint8_t)transition;
        if (!squid_transition_set_contains(transitions, transition_index)) continue;
        if (decode_drive_code(first_bytes, transition_index) !=
            decode_drive_code(second_bytes, transition_index)) {
            return false;
        }
    }
    return true;
}

bool squid_waveform_phase_is_idle(const squid_waveform_phases_t* phases, int phase_index,
                                const squid_transition_set_t* transitions) {
    const uint8_t* bytes_of_phase = phase_bytes(phases, phase_index);
    for (int transition = 0; transition < 256; transition++) {
        uint8_t transition_index = (uint8_t)transition;
        if (transitions && !squid_transition_set_contains(transitions, transition_index)) continue;
        uint8_t drive_code = decode_drive_code(bytes_of_phase, transition_index);
        if (drive_code == SQUID_DRIVE_TOWARD_BLACK || drive_code == SQUID_DRIVE_TOWARD_WHITE) {
            return false;
        }
    }
    return true;
}
