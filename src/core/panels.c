/*
 * squid: panel timing presets.
 *
 * Every number says where it came from. "code" means read out of working
 * driver code for that panel, not a datasheet; treat those as known-good
 * values, not limits.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_timing.h"

/*
 * Metalio E-Ink4-Plus glass, 1216 x 684, 8-bit bus. The vendor uses two names:
 *   - ED047TC2 / ED047TC2_1216 in its README and board config
 *   - E0470A14-AF in the display code its firmware runs, which also quotes
 *     sections of that panel's specification
 * Both entries in its display list have the same size, bus and clock. Which
 * name is on the glass is not known, and no datasheet is available (the plain
 * ED047TC2 in the same list is a 960 x 540 panel). Sources (all "code"):
 *   - Metalio-E-INK4-Plus main/boards/common/display/epdiy/panel/epd_board_adapter.c
 *     (pixel_clock 20 MHz, le_high_time 9, line_front_porch 4,
 *      dummy_clocks_after_data 10 "E0470A14-AF section 6.3.1")
 *   - the same firmware's output_lcd/lcd_driver.c (line rounded to whole µs,
 *     CKV high to the data-window end, >= 1 µs high and low "E0470A14-AF", STV low for one CKV then data, CKV runs lines + 5)
 * Result: 340-clock (17 µs) lines, CKV 15.9 µs high / 1.1 µs low, ~85 Hz.
 * max_frame_rate_hz is unknown for this glass, so it is not enforced.
 */
const squid_panel_timing_t squid_panel_ED047TC2_1216 = {
    .name = "ED047TC2_1216 (Metalio E-Ink4-Plus)",
    .width = 1216,
    .height = 684,
    .bus_width_bits = 8,
    .pixel_clock_hz = 20000000,
    .latch_enable_clocks = 9,
    .back_porch_clocks = 4,
    .dummy_clocks = 10,
    .round_line_to_whole_us = true,
    /* SPV line + 2 hold lines: row 0 is latched by the 5th CKV pulse, when
     * the first gate line turns on (datasheet of the related ED047TC1:
     * "After 5CKV, gate line is on"). */
    .lead_in_lines = 3,
    .trailing_lines = 5, /* code: "lines + 5" CKV pulses */
    .max_pixel_clock_hz = 0,
    .min_latch_enable_ns = 0,
    .min_gate_clock_high_ns = 1000,
    .min_gate_clock_low_ns = 1000,
    .max_gate_clock_hz = 0,
    /* From the ED047TC1 datasheet (page 13), a related panel: tSU, tH >= 100 ns. */
    .min_gate_start_setup_ns = 100,
    .min_gate_start_hold_ns = 100,
    .max_frame_rate_hz = 0,
};

/*
 * ED047TC1, 960 x 540, 8-bit bus. Source: E Ink ED047TC1 technical
 * specification v1.0, section 6-3 AC characteristics:
 * tcy >= 16.67 ns (60 MHz), XLE >= 300 ns, CKV <= 200 kHz with >= 0.5 µs
 * high and low, refresh <= 85 Hz, first gate line on after 5 CKV.
 * Horizontal porches are borrowed from the panel above (not in the datasheet).
 */
const squid_panel_timing_t squid_panel_ED047TC1 = {
    .name = "ED047TC1",
    .width = 960,
    .height = 540,
    .bus_width_bits = 8,
    .pixel_clock_hz = 20000000,
    .latch_enable_clocks = 9,
    .back_porch_clocks = 4,
    .dummy_clocks = 10,
    .round_line_to_whole_us = false,
    /* As above: row 0 in line 3 is latched and shown in line 4, during the 5th
     * CKV high ("After 5CKV, gate line is on"; line 0 has the first). */
    .lead_in_lines = 3,
    .trailing_lines = 1,
    .max_pixel_clock_hz = 60000000,
    .min_latch_enable_ns = 300,
    .min_gate_clock_high_ns = 500,
    .min_gate_clock_low_ns = 500,
    .max_gate_clock_hz = 200000,
    .min_gate_start_setup_ns = 100, /* tSU, page 13 */
    .min_gate_start_hold_ns = 100,  /* tH, page 13 */
    .max_frame_rate_hz = 85,
};
