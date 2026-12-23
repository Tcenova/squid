/*
 * squid: scan timing model (see squid_timing.h for the line layout).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_timing.h"

#include <string.h>

#define NANOSECONDS_PER_SECOND 1000000000ull
#define MICROSECONDS_PER_SECOND 1000000ull

/* CKV high time is rounded up to this step, as epdiy does. */
#define GATE_CLOCK_STEP_NS 100u

/* SPV setup aimed for when the caller does not choose XLE's place: well above
 * the 100 ns a typical gate driver asks for. */
#define GATE_START_SETUP_TARGET_NS 400u

/* The data window moves later with XLE, plus this: the time from XLE's end to
 * the data start must not shrink. */
#define LATCH_TO_DATA_EXTRA_CLOCKS 1u

/* Adds a limit violation to the report, if there is one and it has room. */
static void report_issue(squid_timing_report_t* report, const char* description) {
    if (report && report->issue_count < SQUID_TIMING_MAX_ISSUES) {
        report->issues[report->issue_count++] = description;
    }
}

/* numerator / denominator, rounded up. */
static uint64_t divide_rounding_up(uint64_t numerator, uint64_t denominator) {
    return (numerator + denominator - 1) / denominator;
}

/* Duration of `clock_count` pixel clocks, truncated to whole nanoseconds. */
static uint32_t clocks_to_ns(uint64_t clock_count, uint32_t pixel_clock_hz) {
    return (uint32_t)(clock_count * NANOSECONDS_PER_SECOND / pixel_clock_hz);
}

/*
 * Line length in pixel clocks before any frame-rate stretching.
 * With round_line_to_whole_us this reproduces epdiy's LCD driver arithmetic:
 * line_us = (clocks - 1) / pixel_clock in whole microseconds, plus one.
 */
static uint32_t unstretched_line_clocks(const squid_panel_timing_t* panel, uint32_t pixel_clock_hz,
                                        uint32_t minimum_clocks) {
    if (!panel->round_line_to_whole_us) return minimum_clocks;
    uint64_t line_us = (uint64_t)(minimum_clocks - 1) * MICROSECONDS_PER_SECOND / pixel_clock_hz + 1;
    return (uint32_t)(line_us * pixel_clock_hz / MICROSECONDS_PER_SECOND);
}

/* Lengthen the line, if needed, so that a whole frame stays within max_frame_rate_hz. */
static uint32_t stretch_line_for_frame_rate(const squid_panel_timing_t* panel,
                                            uint32_t pixel_clock_hz, uint32_t frame_lines,
                                            uint32_t line_clocks) {
    if (!panel->max_frame_rate_hz) return line_clocks;
    uint64_t shortest_line_ns = divide_rounding_up(
        NANOSECONDS_PER_SECOND, (uint64_t)panel->max_frame_rate_hz * frame_lines);
    if (clocks_to_ns(line_clocks, pixel_clock_hz) >= shortest_line_ns) return line_clocks;

    if (panel->round_line_to_whole_us) {
        uint64_t line_us = divide_rounding_up(shortest_line_ns, 1000);
        return (uint32_t)(line_us * pixel_clock_hz / MICROSECONDS_PER_SECOND);
    }
    return (uint32_t)divide_rounding_up(shortest_line_ns * pixel_clock_hz, NANOSECONDS_PER_SECOND);
}

/*
 * CKV stays high until the data window has ended (rounded up to a 100 ns
 * step), then goes low for the rest of the line. Both phases are kept at or
 * above the panel minimums where the line allows it.
 */
static uint32_t choose_gate_clock_high_ns(const squid_panel_timing_t* panel, uint32_t line_ns,
                                          uint32_t data_end_ns) {
    uint32_t high_ns = (uint32_t)divide_rounding_up(data_end_ns, GATE_CLOCK_STEP_NS) *
                       GATE_CLOCK_STEP_NS;
    if (high_ns < panel->min_gate_clock_high_ns) high_ns = panel->min_gate_clock_high_ns;
    bool line_fits_minimum_low = line_ns > panel->min_gate_clock_low_ns;
    if (line_fits_minimum_low && high_ns > line_ns - panel->min_gate_clock_low_ns) {
        high_ns = line_ns - panel->min_gate_clock_low_ns;
    }
    return high_ns;
}

/* Compare the derived timing with every known panel limit. Returns true if all pass. */
static bool check_panel_limits(const squid_panel_timing_t* panel, const squid_scan_timing_t* timing,
                               uint32_t data_end_ns, squid_timing_report_t* report) {
    bool all_limits_met = true;
    if (timing->front_porch_clocks < panel->dummy_clocks) {
        report_issue(report, "line shorter than XLE + back porch + data + dummy clocks");
        all_limits_met = false;
    }
    if (panel->max_pixel_clock_hz && timing->pixel_clock_hz > panel->max_pixel_clock_hz) {
        report_issue(report, "XCL above the panel maximum");
        all_limits_met = false;
    }
    if (panel->min_latch_enable_ns &&
        clocks_to_ns(panel->latch_enable_clocks, timing->pixel_clock_hz) <
            panel->min_latch_enable_ns) {
        report_issue(report, "XLE pulse shorter than the panel minimum");
        all_limits_met = false;
    }
    if (panel->min_gate_clock_high_ns && timing->gate_clock_high_ns < panel->min_gate_clock_high_ns) {
        report_issue(report, "CKV high time below the panel minimum");
        all_limits_met = false;
    }
    if (panel->min_gate_clock_low_ns && timing->gate_clock_low_ns < panel->min_gate_clock_low_ns) {
        report_issue(report, "CKV low time below the panel minimum");
        all_limits_met = false;
    }
    if (panel->max_gate_clock_hz &&
        NANOSECONDS_PER_SECOND / timing->line_ns > panel->max_gate_clock_hz) {
        report_issue(report, "CKV (line) frequency above the panel maximum");
        all_limits_met = false;
    }
    if (panel->max_frame_rate_hz &&
        timing->frame_rate_millihertz > (uint32_t)panel->max_frame_rate_hz * 1000u) {
        report_issue(report, "frame rate above the panel maximum");
        all_limits_met = false;
    }
    if (timing->gate_clock_high_ns < data_end_ns) {
        report_issue(report, "CKV falls before the data window ends");
        all_limits_met = false;
    }
    return all_limits_met;
}

squid_err_t squid_timing_derive(const squid_panel_timing_t* panel, uint32_t peripheral_clock_hz,
                            squid_scan_timing_t* timing_out, squid_timing_report_t* report_out) {
    if (report_out) memset(report_out, 0, sizeof(*report_out));
    if (!panel || !timing_out || !peripheral_clock_hz) return SQUID_ERR_ARG;
    if (!panel->pixel_clock_hz || !panel->width || !panel->height) return SQUID_ERR_ARG;
    if (panel->bus_width_bits != 8 && panel->bus_width_bits != 16) return SQUID_ERR_ARG;
    /* Two bits per pixel: a row must fill a whole number of bus words. */
    if ((panel->width * 2u) % panel->bus_width_bits != 0) return SQUID_ERR_ARG;

    squid_scan_timing_t timing;
    memset(&timing, 0, sizeof(timing));

    uint32_t clock_divider = (uint32_t)divide_rounding_up(peripheral_clock_hz, panel->pixel_clock_hz);
    timing.pixel_clock_hz = peripheral_clock_hz / clock_divider;

    timing.data_clocks = panel->width * 2u / panel->bus_width_bits;
    timing.latch_enable_clocks = panel->latch_enable_clocks;
    timing.back_porch_clocks = panel->back_porch_clocks;
    timing.frame_lines = panel->height + panel->lead_in_lines + panel->trailing_lines;

    uint32_t clocks_before_data_end =
        panel->latch_enable_clocks + panel->back_porch_clocks + timing.data_clocks;
    uint32_t minimum_line_clocks = clocks_before_data_end + panel->dummy_clocks;

    uint32_t line_clocks = unstretched_line_clocks(panel, timing.pixel_clock_hz, minimum_line_clocks);
    line_clocks = stretch_line_for_frame_rate(panel, timing.pixel_clock_hz, timing.frame_lines,
                                              line_clocks);
    timing.line_clocks = line_clocks;
    timing.front_porch_clocks = line_clocks - clocks_before_data_end;
    timing.line_ns = clocks_to_ns(line_clocks, timing.pixel_clock_hz);

    uint32_t data_end_ns = (uint32_t)divide_rounding_up(
        (uint64_t)clocks_before_data_end * NANOSECONDS_PER_SECOND, timing.pixel_clock_hz);
    timing.gate_clock_high_ns = choose_gate_clock_high_ns(panel, timing.line_ns, data_end_ns);
    timing.gate_clock_low_ns =
        timing.line_ns > timing.gate_clock_high_ns ? timing.line_ns - timing.gate_clock_high_ns : 0;

    uint64_t frame_ns = (uint64_t)timing.frame_lines * timing.line_ns;
    timing.frame_us = (uint32_t)(frame_ns / 1000);
    timing.frame_rate_millihertz = (uint32_t)(NANOSECONDS_PER_SECOND * 1000ull / frame_ns);

    *timing_out = timing;
    bool all_limits_met = check_panel_limits(panel, &timing, data_end_ns, report_out);
    return all_limits_met ? SQUID_OK : SQUID_ERR_TIMING;
}

/* SPV setup or hold within [minimum, CKV high - minimum]. 0 minimum: unknown, not checked. */
static bool gate_start_time_is_valid(int32_t time_ns, uint16_t minimum_ns, uint32_t gate_clock_high_ns) {
    if (!minimum_ns) return true;
    return time_ns >= (int32_t)minimum_ns && time_ns <= (int32_t)gate_clock_high_ns - (int32_t)minimum_ns;
}

squid_err_t squid_timing_place_latch(const squid_panel_timing_t* panel, const squid_scan_timing_t* timing,
                                 uint32_t gate_clock_fall_ns, uint32_t gate_clock_rise_ns,
                                 uint32_t latch_offset_clocks, squid_latch_placement_t* placement_out,
                                 squid_timing_report_t* report_out) {
    if (report_out) memset(report_out, 0, sizeof(*report_out));
    if (!panel || !timing || !placement_out || !timing->pixel_clock_hz) return SQUID_ERR_ARG;
    if (gate_clock_rise_ns <= gate_clock_fall_ns) return SQUID_ERR_ARG;

    uint32_t setup_target_ns = GATE_START_SETUP_TARGET_NS;
    if (setup_target_ns < panel->min_gate_start_setup_ns) setup_target_ns = panel->min_gate_start_setup_ns;
    if (!latch_offset_clocks && setup_target_ns > gate_clock_fall_ns) {
        latch_offset_clocks = (uint32_t)divide_rounding_up(
            (uint64_t)(setup_target_ns - gate_clock_fall_ns) * timing->pixel_clock_hz, NANOSECONDS_PER_SECOND);
    }

    squid_latch_placement_t placement;
    placement.latch_offset_clocks = latch_offset_clocks;
    placement.data_delay_clocks = latch_offset_clocks ? latch_offset_clocks + LATCH_TO_DATA_EXTRA_CLOCKS : 0;
    uint32_t latch_start_ns = clocks_to_ns(latch_offset_clocks, timing->pixel_clock_hz);
    placement.gate_start_setup_ns = (int32_t)(latch_start_ns + gate_clock_fall_ns);
    placement.gate_start_hold_ns = (int32_t)timing->line_ns - (int32_t)(latch_start_ns + gate_clock_rise_ns);
    *placement_out = placement;

    bool all_limits_met = true;
    if (clocks_to_ns(timing->latch_enable_clocks, timing->pixel_clock_hz) >= gate_clock_rise_ns) {
        report_issue(report_out, "XLE ends after CKV rises");
        all_limits_met = false;
    }
    if (placement.data_delay_clocks > timing->front_porch_clocks) {
        report_issue(report_out, "front porch too short to move XLE and the data into the line");
        all_limits_met = false;
    }
    if (!gate_start_time_is_valid(placement.gate_start_setup_ns, panel->min_gate_start_setup_ns,
                                  timing->gate_clock_high_ns)) {
        report_issue(report_out, "SPV setup time outside the panel limits");
        all_limits_met = false;
    }
    if (!gate_start_time_is_valid(placement.gate_start_hold_ns, panel->min_gate_start_hold_ns,
                                  timing->gate_clock_high_ns)) {
        report_issue(report_out, "SPV hold time outside the panel limits");
        all_limits_met = false;
    }
    return all_limits_met ? SQUID_OK : SQUID_ERR_TIMING;
}
