/*
 * squid tests: build small synthetic waveforms in the epdiy table format,
 * so tests can state exactly what each phase does.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "boards/common/display/epdiy/epd_internals.h"
#include "squid/squid_waveform.h"

#define TEST_WAVEFORM_MAX_PHASES 32
#define TEST_WAVEFORM_MAX_RANGES 4

/* A one-mode waveform whose phase tables tests fill in directly. */
typedef struct {
    uint8_t phase_bytes[TEST_WAVEFORM_MAX_RANGES][TEST_WAVEFORM_MAX_PHASES * 64];
    EpdWaveformPhases phases[TEST_WAVEFORM_MAX_RANGES];
    const EpdWaveformPhases* phases_by_range[TEST_WAVEFORM_MAX_RANGES];
    EpdWaveformMode mode;
    const EpdWaveformMode* mode_list[1];
    EpdWaveformTempInterval temperature_ranges[TEST_WAVEFORM_MAX_RANGES];
    EpdWaveform waveform;
} test_waveform_t;

/*
 * Set up `waveform` with one mode of type `mode`, `range_count` temperature
 * ranges of 5 °C each starting at 0 °C, and `phase_count` all-hold phases.
 */
void test_waveform_init(test_waveform_t* waveform, int mode, int range_count, int phase_count);

/* Set one entry of one phase in one temperature range. */
void test_waveform_set(test_waveform_t* waveform, int range_index, int phase_index,
                       uint8_t current_level, uint8_t target_level, uint8_t drive_code);

/* Set the same drive code for every transition of one phase. */
void test_waveform_set_whole_phase(test_waveform_t* waveform, int range_index, int phase_index,
                                   uint8_t drive_code);

/* A phase that pushes every pixel toward its target: black for a darker
 * target, white for a lighter one, hold when unchanged. */
void test_waveform_set_toward_target(test_waveform_t* waveform, int range_index, int phase_index);

static inline const squid_waveform_t* test_waveform_get(const test_waveform_t* waveform) {
    return &waveform->waveform;
}
