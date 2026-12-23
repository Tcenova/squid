/** @file
 * squid: scan timing model.
 *
 * A panel is described with datasheet-style numbers (squid_panel_timing_t).
 * squid_timing_derive() turns them into the line and frame timing that the scan
 * backend programs, and checks every limit it knows. It is pure arithmetic, so
 * it runs in the host tests.
 *
 * Peripheral mapping (LCD_CAM in RGB mode):
 *   pixel clock (PCLK) -> XCL      HSYNC -> XLE      DE -> XSTL
 *   VSYNC -> SPV                   CKV from an MCPWM timer re-synced to HSYNC
 *
 * One line, in pixel clocks:
 *   | latch enable (XLE) | back porch | data (XSTL low) | front porch (dummy + padding) |
 * CKV is high for gate_clock_high_ns (at least until the data window ends)
 * and low for gate_clock_low_ns per line. The scan backend places the low
 * part around XLE, so the gate is off while the source outputs change (see
 * squid_scan.h); this model only fixes the two durations.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** A panel's timing, in datasheet terms. */
typedef struct {
    const char* name;     /**< for logs and reports */
    uint16_t width;       /**< pixels per row along the source drivers */
    uint16_t height;      /**< rows (gate lines) */
    uint8_t bus_width_bits; /**< data bus width: 8 or 16 */

    /** Horizontal timing, in pixel clocks. */
    uint32_t pixel_clock_hz;      /**< requested XCL frequency */
    uint16_t latch_enable_clocks; /**< XLE high time */
    uint16_t back_porch_clocks;   /**< from the end of XLE to the first data clock */
    uint16_t dummy_clocks;        /**< extra clocks after the data, before the next XLE */
    bool round_line_to_whole_us;  /**< round the line period up to whole microseconds,
                                     as epdiy does (its gate-clock generator counts µs) */

    /** Vertical timing, in lines. */
    uint8_t lead_in_lines;  /**< lines from SPV to the first data row */
    uint8_t trailing_lines; /**< extra CKV pulses after the last row */

    /** Panel limits. 0 means unknown, and the check is skipped. */
    uint32_t max_pixel_clock_hz;
    uint16_t min_latch_enable_ns;    /**< shortest XLE high time */
    uint16_t min_gate_clock_high_ns; /**< shortest CKV high time */
    uint16_t min_gate_clock_low_ns;  /**< shortest CKV low time */
    uint32_t max_gate_clock_hz;      /**< fastest CKV (one period per line) */
    /** SPV edges around the CKV low pulse that takes the start bit: SPV falls
     * at least this long before CKV falls (setup) and rises at least this long
     * after CKV rises (hold). Neither may be longer than the CKV high time
     * minus the same limit, or SPV would span a second CKV pulse. */
    uint16_t min_gate_start_setup_ns;
    uint16_t min_gate_start_hold_ns; /**< see min_gate_start_setup_ns */
    uint16_t max_frame_rate_hz; /**< the line is stretched until the frame rate is within this */
} squid_panel_timing_t;

/** The timing the scan backend programs, derived by squid_timing_derive(). */
typedef struct {
    uint32_t pixel_clock_hz; /**< achieved frequency, after the integer clock divider */
    uint32_t data_clocks;    /**< clocks per row of pixel data */
    uint32_t latch_enable_clocks; /**< XLE high time */
    uint32_t back_porch_clocks;   /**< from the end of XLE to the first data clock */
    uint32_t front_porch_clocks; /**< everything after the data window */
    uint32_t line_clocks;         /**< whole line: XLE + back porch + data + front porch */
    uint32_t line_ns;             /**< line period */
    uint32_t gate_clock_high_ns;  /**< CKV high time per line */
    uint32_t gate_clock_low_ns;   /**< CKV low time per line */
    uint32_t frame_lines; /**< lead-in + rows + trailing lines */
    uint32_t frame_us;            /**< frame period: frame_lines * line_ns */
    uint32_t frame_rate_millihertz; /**< 1 / frame period, in mHz */
} squid_scan_timing_t;

/** Most problems one squid_timing_report_t lists. */
#define SQUID_TIMING_MAX_ISSUES 8

/** Human-readable descriptions of every limit the derived timing violates. */
typedef struct {
    int issue_count;                             /**< entries used in issues */
    const char* issues[SQUID_TIMING_MAX_ISSUES]; /**< static strings, one per violated limit */
} squid_timing_report_t;

/**
 * peripheral_clock_hz: the clock feeding the LCD peripheral (for example
 * 160 MHz on the ESP32-S31). The divider is an integer, so the achieved pixel
 * clock is peripheral_clock_hz / ceil(peripheral_clock_hz / requested): never
 * faster than requested.
 * Returns SQUID_ERR_TIMING when a limit is violated; `report_out` (may be NULL)
 * then lists the problems. `timing_out` is filled in either case.
 */
squid_err_t squid_timing_derive(const squid_panel_timing_t* panel, uint32_t peripheral_clock_hz,
                            squid_scan_timing_t* timing_out, squid_timing_report_t* report_out);

/** Where the scan backend puts XLE and the data window in a line. */
typedef struct {
    uint32_t latch_offset_clocks; /**< from the line start to XLE */
    uint32_t data_delay_clocks;   /**< how much later the data window is than in squid_scan_timing_t,
                                       taken out of the front porch */
    int32_t gate_start_setup_ns;  /**< SPV falling to CKV falling */
    int32_t gate_start_hold_ns;   /**< CKV rising to SPV rising */
} squid_latch_placement_t;

/**
 * Places XLE in the line. SPV changes at the line start, and CKV's low pulse
 * follows XLE, so moving XLE into the line gives SPV its setup time.
 *
 * gate_clock_fall_ns and gate_clock_rise_ns are the CKV edges the backend can
 * make, measured from XLE's rising edge. `latch_offset_clocks` 0 selects the
 * smallest offset with a setup of 400 ns, or of the panel's minimum if that is
 * longer. Returns SQUID_ERR_TIMING when a limit is violated; `report_out` (may
 * be NULL) then lists the problems. `placement_out` is filled in either case.
 */
squid_err_t squid_timing_place_latch(const squid_panel_timing_t* panel, const squid_scan_timing_t* timing,
                                 uint32_t gate_clock_fall_ns, uint32_t gate_clock_rise_ns,
                                 uint32_t latch_offset_clocks, squid_latch_placement_t* placement_out,
                                 squid_timing_report_t* report_out);

/** Panel presets. The source of every number is documented in src/core/panels.c. */
extern const squid_panel_timing_t squid_panel_ED047TC2_1216; /**< Metalio E-Ink4-Plus glass (also called E0470A14-AF) */
extern const squid_panel_timing_t squid_panel_ED047TC1;      /**< 960 x 540, from its datasheet */

#ifdef __cplusplus
}
#endif
