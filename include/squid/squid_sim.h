/** @file
 * SQUID: host simulator and debug output (built for the host only).
 *
 * The panel model is deliberately simple. It is meant to show whether a
 * pipeline drives the right pixels, in the right direction, for the right
 * number of frames:
 *   - each pixel has a reflectance between 0.0 (black) and 1.0 (white)
 *   - a black push moves it a fixed fraction of the way toward black,
 *     a white push the same toward white
 * It is not an optical model of any real panel. The grays it produces say
 * nothing about how a waveform looks on real glass.
 *
 * It also tracks the net drive of each pixel (+1 per white push, -1 per black
 * push). Real waveforms aim to keep it near zero, since DC damages the ink.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_engine.h"
#include "squid_timing.h"
#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The panel model: one reflectance and one net drive per pixel. */
typedef struct {
    int width;                     /**< pixels per row */
    int height;                    /**< rows */
    squid_code_packing_t packing;  /**< how drive rows are packed (as the engine renders them) */
    float black_push_strength; /**< fraction of the remaining way to black per black push */
    float white_push_strength; /**< fraction of the remaining way to white per white push */
    float* reflectance;        /**< width * height values, row by row */
    int32_t* net_drive;        /**< width * height values, row by row: white pushes minus black pushes */
    long frames_applied;       /**< frames scanned, repeats counted */
    long pushes_applied;       /**< pixel drives that were not HOLD */
} squid_sim_panel_t;

/** Allocates the model. All pixels start white with zero net drive. */
squid_err_t squid_sim_panel_init(squid_sim_panel_t* panel, int width, int height,
                             squid_code_packing_t packing);
/** Frees the model's arrays. */
void squid_sim_panel_free(squid_sim_panel_t* panel);
/** Sets every pixel to `reflectance` (0.0 black .. 1.0 white). */
void squid_sim_panel_fill_reflectance(squid_sim_panel_t* panel, float reflectance);
/** Sets every pixel's net drive to 0. */
void squid_sim_panel_reset_net_drive(squid_sim_panel_t* panel);

/** Apply one frame `repeat_count` times. Has the signature of squid_frame_sink_t.scan_frame. */
squid_err_t squid_sim_panel_scan_frame(void* panel, const uint8_t* const* drive_rows, int row_count,
                                   int repeat_count);

/** A frame sink that feeds the given simulated panel. */
static inline squid_frame_sink_t squid_sim_panel_sink(squid_sim_panel_t* panel) {
    squid_frame_sink_t sink = {.context = panel, .scan_frame = squid_sim_panel_scan_frame};
    return sink;
}

/** The largest absolute net drive of any pixel since the last reset. */
int32_t squid_sim_panel_max_abs_net_drive(const squid_sim_panel_t* panel);

/** Write an 8-bit grayscale PNG (uncompressed, no external libraries). */
squid_err_t squid_png_write_gray8(const char* path, const uint8_t* pixels, int width, int height);
/** Write the simulated panel's reflectance as a PNG. */
squid_err_t squid_sim_panel_write_png(const squid_sim_panel_t* panel, const char* path);
/** Write a 4-bit image (SQUID layout) as a PNG. */
squid_err_t squid_png_write_levels4(const char* path, const uint8_t* image, int width, int height);

/**
 * Write a VCD waveform file (open it in PulseView or GTKWave) showing the
 * first `line_count` lines of one frame as the scan backend would emit them
 * with `timing`: XCL, XSTL, XLE, CKV, SPV and the 8-bit data bus.
 * drive_rows supplies the bus data (NULL = all zero). `lead_in_lines` lines
 * come before the first data row; SPV is low during line 0.
 * This draws the configured timing; it is not a capture of real hardware.
 */
squid_err_t squid_vcd_write_scan(const char* path, const squid_scan_timing_t* timing,
                             int lead_in_lines, const uint8_t* const* drive_rows, int row_count,
                             int line_count);

#ifdef __cplusplus
}
#endif
