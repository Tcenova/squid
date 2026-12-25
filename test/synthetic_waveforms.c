/*
 * squid tests: synthetic waveform builder (see synthetic_waveforms.h).
 * SPDX-License-Identifier: MIT
 */
#include "synthetic_waveforms.h"

#include <string.h>

void test_waveform_init(test_waveform_t* waveform, int mode, int range_count, int phase_count) {
    memset(waveform, 0, sizeof(*waveform));
    for (int range_index = 0; range_index < range_count; range_index++) {
        waveform->phases[range_index].phases = phase_count;
        waveform->phases[range_index].luts = waveform->phase_bytes[range_index];
        waveform->phases[range_index].phase_times = NULL;
        waveform->phases_by_range[range_index] = &waveform->phases[range_index];
        waveform->temperature_ranges[range_index].min = range_index * 5;
        waveform->temperature_ranges[range_index].max = range_index * 5 + 5;
    }
    waveform->mode.type = (uint8_t)mode;
    waveform->mode.temp_ranges = (uint8_t)range_count;
    waveform->mode.range_data = waveform->phases_by_range;
    waveform->mode_list[0] = &waveform->mode;
    waveform->waveform.num_modes = 1;
    waveform->waveform.num_temp_ranges = (uint8_t)range_count;
    waveform->waveform.mode_data = waveform->mode_list;
    waveform->waveform.temp_intervals = waveform->temperature_ranges;
}

void test_waveform_set(test_waveform_t* waveform, int range_index, int phase_index,
                       uint8_t current_level, uint8_t target_level, uint8_t drive_code) {
    uint8_t* phase = &waveform->phase_bytes[range_index][phase_index * 64];
    uint8_t* packed = &phase[target_level * 4 + current_level / 4];
    int shift = 6 - 2 * (current_level % 4);
    *packed = (uint8_t)((*packed & ~(3 << shift)) | ((drive_code & 3) << shift));
}

void test_waveform_set_whole_phase(test_waveform_t* waveform, int range_index, int phase_index,
                                   uint8_t drive_code) {
    for (int target_level = 0; target_level < 16; target_level++) {
        for (int current_level = 0; current_level < 16; current_level++) {
            test_waveform_set(waveform, range_index, phase_index, (uint8_t)current_level,
                              (uint8_t)target_level, drive_code);
        }
    }
}

void test_waveform_set_toward_target(test_waveform_t* waveform, int range_index, int phase_index) {
    for (int target_level = 0; target_level < 16; target_level++) {
        for (int current_level = 0; current_level < 16; current_level++) {
            uint8_t drive_code = SQUID_DRIVE_HOLD;
            if (target_level < current_level) drive_code = SQUID_DRIVE_TOWARD_BLACK;
            if (target_level > current_level) drive_code = SQUID_DRIVE_TOWARD_WHITE;
            test_waveform_set(waveform, range_index, phase_index, (uint8_t)current_level,
                              (uint8_t)target_level, drive_code);
        }
    }
}
