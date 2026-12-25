/*
 * SQUID tests: scan timing model (src/core/timing.c, src/core/panels.c).
 * Expected numbers are worked out by hand in the comments.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "squid/squid_timing.h"
#include "test_framework.h"

#define ESP32S31_LCD_CLOCK_HZ 160000000u

/*
 * The 1216 x 684 panel, 20 MHz pixel clock:
 *   data = 1216 px * 2 bits / 8 = 304 clocks
 *   XLE 9 + back porch 4 + data 304 = 317 clocks (15.85 µs) + dummy 10 = 327
 *   epdiy rounding: (327 - 1) / 20 MHz = 16.3 µs -> 16, + 1 = 17 µs = 340 clocks
 *   CKV high: 15.85 µs rounded up to 100 ns = 15.9 µs, low 1.1 µs
 *   lines: 684 + 3 lead-in + 5 trailing = 692; frame 692 * 17 µs = 11.764 ms
 * The scan bring-up app measures the same on the pins (17 µs lines, ~85 Hz).
 */
static void test_metalio_panel_timing(void) {
    squid_scan_timing_t timing;
    squid_timing_report_t report;
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_derive(&squid_panel_ED047TC2_1216, ESP32S31_LCD_CLOCK_HZ,
                                              &timing, &report));
    CHECK_EQUAL_INT(0, report.issue_count);
    CHECK_EQUAL_INT(20000000, timing.pixel_clock_hz);
    CHECK_EQUAL_INT(304, timing.data_clocks);
    CHECK_EQUAL_INT(340, timing.line_clocks);
    CHECK_EQUAL_INT(23, timing.front_porch_clocks);
    CHECK_EQUAL_INT(17000, timing.line_ns);
    CHECK_EQUAL_INT(15900, timing.gate_clock_high_ns);
    CHECK_EQUAL_INT(1100, timing.gate_clock_low_ns);
    CHECK_EQUAL_INT(692, timing.frame_lines); /* 3 lead-in + 684 rows + 5 trailing */
    CHECK_EQUAL_INT(11764, timing.frame_us);
    CHECK_EQUAL_INT(85005, timing.frame_rate_millihertz);
}

/*
 * ED047TC1, 20 MHz: data 240 clocks, 263 clocks unstretched (13.15 µs),
 * 544 lines (3 lead-in + 540 rows + 1 trailing). The datasheet caps refresh at 85 Hz, so the line is stretched:
 *   shortest line = ceil(1e9 / (85 * 544)) = 21627 ns -> 433 clocks = 21650 ns
 *   CKV high: XLE + porch + data = 253 clocks = 12.65 µs -> 12.7 µs
 *   frame rate = 1e12 mHz / (544 * 21650) = 84906.9 mHz, truncated to 84906
 */
static void test_ed047tc1_is_stretched_to_its_frame_rate_limit(void) {
    squid_scan_timing_t timing;
    squid_timing_report_t report;
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_derive(&squid_panel_ED047TC1, ESP32S31_LCD_CLOCK_HZ, &timing,
                                              &report));
    CHECK_EQUAL_INT(0, report.issue_count);
    CHECK_EQUAL_INT(240, timing.data_clocks);
    CHECK_EQUAL_INT(544, timing.frame_lines);
    CHECK_EQUAL_INT(433, timing.line_clocks);
    CHECK_EQUAL_INT(21650, timing.line_ns);
    CHECK_EQUAL_INT(12700, timing.gate_clock_high_ns);
    CHECK_EQUAL_INT(84906, timing.frame_rate_millihertz);
}

static bool report_mentions(const squid_timing_report_t* report, const char* fragment) {
    for (int issue_index = 0; issue_index < report->issue_count; issue_index++) {
        if (strstr(report->issues[issue_index], fragment)) return true;
    }
    return false;
}

/* 80 MHz on ED047TC1 breaks two limits: XCL max 60 MHz, and 9 clocks of XLE
 * at 80 MHz is 112 ns, below the 300 ns minimum. */
static void test_violations_are_reported(void) {
    squid_panel_timing_t too_fast = squid_panel_ED047TC1;
    too_fast.pixel_clock_hz = 80000000;
    squid_scan_timing_t timing;
    squid_timing_report_t report;
    CHECK_EQUAL_INT(SQUID_ERR_TIMING,
                    squid_timing_derive(&too_fast, ESP32S31_LCD_CLOCK_HZ, &timing, &report));
    CHECK(report_mentions(&report, "XCL above"));
    CHECK(report_mentions(&report, "XLE pulse shorter"));
}

static void test_short_line_breaks_gate_clock_low_minimum(void) {
    squid_panel_timing_t no_room = squid_panel_ED047TC2_1216;
    no_room.round_line_to_whole_us = false; /* 327 clocks: 0.5 µs after the data */
    squid_scan_timing_t timing;
    squid_timing_report_t report;
    CHECK_EQUAL_INT(SQUID_ERR_TIMING,
                    squid_timing_derive(&no_room, ESP32S31_LCD_CLOCK_HZ, &timing, &report));
    CHECK(report_mentions(&report, "CKV falls before the data window ends"));
}

/*
 * The example panel with the ESP32-S31's CKV edges: fall 62 ns after XLE,
 * rise 88 timer ticks (1100 ns) later, at 1162 ns.
 *   offset = ceil((400 - 62) ns / 50 ns) = 7 clocks = 350 ns
 *   SPV setup = 350 + 62 = 412 ns, hold = 17000 - (350 + 1162) = 15488 ns
 *   allowed: 100 ns .. CKV high 15900 - 100 = 15800 ns
 */
static void test_latch_placement_meets_gate_start_limits(void) {
    squid_scan_timing_t timing;
    squid_latch_placement_t placement;
    squid_timing_report_t report;
    squid_timing_derive(&squid_panel_ED047TC2_1216, ESP32S31_LCD_CLOCK_HZ, &timing, NULL);
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_place_latch(&squid_panel_ED047TC2_1216, &timing, 62, 1162, 0, &placement,
                                                   &report));
    CHECK_EQUAL_INT(0, report.issue_count);
    CHECK_EQUAL_INT(7, placement.latch_offset_clocks);
    CHECK_EQUAL_INT(8, placement.data_delay_clocks);
    CHECK_EQUAL_INT(412, placement.gate_start_setup_ns);
    CHECK_EQUAL_INT(15488, placement.gate_start_hold_ns);
}

/* A panel that needs more setup than the 400 ns default gets it:
 * ceil((600 - 62) / 50) = 11 clocks, 612 ns. */
static void test_latch_placement_follows_the_panel_setup_limit(void) {
    squid_panel_timing_t slow_gate_driver = squid_panel_ED047TC2_1216;
    slow_gate_driver.min_gate_start_setup_ns = 600;
    squid_scan_timing_t timing;
    squid_latch_placement_t placement;
    squid_timing_derive(&slow_gate_driver, ESP32S31_LCD_CLOCK_HZ, &timing, NULL);
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_place_latch(&slow_gate_driver, &timing, 62, 1162, 0, &placement, NULL));
    CHECK_EQUAL_INT(11, placement.latch_offset_clocks);
    CHECK_EQUAL_INT(612, placement.gate_start_setup_ns);
}

static void test_latch_placement_violations_are_reported(void) {
    squid_panel_timing_t panel = squid_panel_ED047TC2_1216;
    squid_scan_timing_t timing;
    squid_latch_placement_t placement;
    squid_timing_report_t report;
    squid_timing_derive(&panel, ESP32S31_LCD_CLOCK_HZ, &timing, NULL);

    /* Setup: 1 clock + 62 ns = 112 ns, below 150. Unknown (0) is not checked. */
    panel.min_gate_start_setup_ns = 150;
    CHECK_EQUAL_INT(SQUID_ERR_TIMING, squid_timing_place_latch(&panel, &timing, 62, 1162, 1, &placement, &report));
    CHECK(report_mentions(&report, "SPV setup"));
    panel.min_gate_start_setup_ns = 0;
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_place_latch(&panel, &timing, 62, 1162, 1, &placement, &report));

    /* Hold: 15488 ns, below 15600 (and above the matching upper limit). */
    panel.min_gate_start_hold_ns = 15600;
    CHECK_EQUAL_INT(SQUID_ERR_TIMING, squid_timing_place_latch(&panel, &timing, 62, 1162, 0, &placement, &report));
    CHECK(report_mentions(&report, "SPV hold"));

    /* 23 front porch clocks hold an offset of 22 (plus one for the data), not 23. */
    panel.min_gate_start_hold_ns = 0;
    CHECK_EQUAL_INT(SQUID_OK, squid_timing_place_latch(&panel, &timing, 62, 1162, 22, &placement, &report));
    CHECK_EQUAL_INT(SQUID_ERR_TIMING, squid_timing_place_latch(&panel, &timing, 62, 1162, 23, &placement, &report));
    CHECK(report_mentions(&report, "front porch"));

    /* XLE is 450 ns long: CKV must not rise before it ends. */
    CHECK_EQUAL_INT(SQUID_ERR_TIMING, squid_timing_place_latch(&panel, &timing, 62, 440, 0, &placement, &report));
    CHECK(report_mentions(&report, "XLE ends after"));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_timing_place_latch(&panel, &timing, 62, 62, 0, &placement, &report));
}

static void test_pixel_clock_is_never_faster_than_requested(void) {
    squid_panel_timing_t panel = squid_panel_ED047TC2_1216;
    panel.pixel_clock_hz = 22000000; /* 160 / 22 = 7.27 -> divider 8 -> 20 MHz */
    squid_scan_timing_t timing;
    squid_timing_derive(&panel, ESP32S31_LCD_CLOCK_HZ, &timing, NULL);
    CHECK_EQUAL_INT(20000000, timing.pixel_clock_hz);

    squid_timing_derive(&squid_panel_ED047TC2_1216, 240000000u, &timing, NULL); /* divider 12 */
    CHECK_EQUAL_INT(20000000, timing.pixel_clock_hz);
}

static void test_rejects_bad_arguments(void) {
    squid_panel_timing_t panel = squid_panel_ED047TC2_1216;
    squid_scan_timing_t timing;
    panel.bus_width_bits = 12;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_timing_derive(&panel, ESP32S31_LCD_CLOCK_HZ, &timing, NULL));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_timing_derive(&squid_panel_ED047TC1, 0, &timing, NULL));
}

int main(void) {
    printf("test_timing\n");
    RUN_TEST(test_metalio_panel_timing);
    RUN_TEST(test_ed047tc1_is_stretched_to_its_frame_rate_limit);
    RUN_TEST(test_violations_are_reported);
    RUN_TEST(test_short_line_breaks_gate_clock_low_minimum);
    RUN_TEST(test_latch_placement_meets_gate_start_limits);
    RUN_TEST(test_latch_placement_follows_the_panel_setup_limit);
    RUN_TEST(test_latch_placement_violations_are_reported);
    RUN_TEST(test_pixel_clock_is_never_faster_than_requested);
    RUN_TEST(test_rejects_bad_arguments);
    return test_summary();
}
