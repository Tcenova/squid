/*
 * squid: panel timing presets.
 *
 * Sources are given per panel. "Driver code" values are known to work, but are
 * not limits.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_timing.h"

/*
 * ED047TC2_1216 (also called E0470A14-AF), 1216 x 684, 8-bit bus. Not the
 * 960 x 540 ED047TC2. Source: driver code (Metalio-E-INK4-Plus,
 * epd_board_adapter.c and lcd_driver.c), except where noted.
 * Result: 340-clock (17 µs) lines, CKV 15.9 µs high / 1.1 µs low, ~85 Hz.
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
     * the first gate line turns on (ED047TC1 datasheet, a related panel). */
    .lead_in_lines = 3,
    .trailing_lines = 5,
    .max_pixel_clock_hz = 0,
    .min_latch_enable_ns = 0,
    .min_gate_clock_high_ns = 1000,
    .min_gate_clock_low_ns = 1000,
    .max_gate_clock_hz = 0,
    /* tSU, tH: ED047TC1 datasheet, page 13. */
    .min_gate_start_setup_ns = 100,
    .min_gate_start_hold_ns = 100,
    .max_frame_rate_hz = 0,
};

/*
 * ED047TC1, 960 x 540, 8-bit bus. Source: E Ink ED047TC1 technical
 * specification v1.0, section 6-3 AC characteristics:
 * tcy >= 16.67 ns (60 MHz), XLE >= 300 ns, CKV <= 200 kHz with >= 0.5 µs
 * high and low, refresh <= 85 Hz, first gate line on after 5 CKV.
 * Horizontal porches are the panel's above (not in the datasheet).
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
