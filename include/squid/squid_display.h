/** @file
 * squid: a complete display from one board description (ESP-IDF only).
 *
 * Describe the board once, as constant data and a few functions
 * (squid_board_t), create the display, and update it:
 *
 *   static const squid_board_t board = {...};
 *
 *   squid_display_config_t config = {.board = &board, .power_hold_ms = 30000};
 *   squid_display_t* display;
 *   squid_display_create(&config, &display);
 *   squid_display_update(display, image, SQUID_REFRESH_FULL, NULL);
 *
 * The display owns the scan, the engine, their buffers and the panel power. It
 * powers the panel up for each update, checks for power faults, and drives
 * every pixel again when the glass state is unknown (after creation, a failure
 * or a VCOM calibration).
 *
 * For anything it does not cover, use the parts directly: squid_engine.h,
 * squid_scan.h and squid_board.h.
 *
 * One task at a time may use a display.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_board.h"
#include "squid_engine.h"
#include "squid_scan.h"
#include "squid_timing.h"
#include "squid_types.h"
#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The waveforms the refresh types drive with. They must stay valid. */
typedef struct {
    const squid_waveform_t* full;    /**< its GC16, for SQUID_REFRESH_FULL and _CLEAR; required */
    const squid_waveform_t* partial; /**< its GC16, for SQUID_REFRESH_PARTIAL; NULL: `full` */
    const squid_waveform_t* fast;    /**< its DU, for SQUID_REFRESH_FAST; NULL: `full` */
} squid_display_waveforms_t;

/**
 * A board: how its panel is wired, powered and driven. Meant to be a constant
 * (`static const` in C, `constexpr` in C++), so it stays in flash.
 */
typedef struct {
    const squid_panel_timing_t* panel; /**< a preset (squid_timing.h) or the board's own */
    squid_scan_pins_t pins;            /**< where the panel signals are wired */
    squid_code_packing_t packing;      /**< pixel order on the data bus */

    void* context; /**< passed to the functions below */
    /**
     * Creates the panel's power supply, with the panel unpowered, and fills in
     * its functions: from a power chip driver (squid_tps65185_create_ops()) or
     * the board's own. power_on, power_off and set_output_enable are required.
     * Called once, by squid_display_create(); the display calls `destroy`.
     * Return SQUID_ERR_UNSUPPORTED if the supply cannot drive the VCOM asked for.
     */
    squid_err_t (*create_power)(void* context, const squid_power_options_t* options,
                                squid_board_ops_t* power_out);
    /** The waveforms to drive with. Called once, by squid_display_create(). */
    squid_err_t (*get_waveforms)(void* context, squid_display_waveforms_t* waveforms_out);
    /** Optional. Called first by squid_display_create(): makes the power supply
     * reachable and switches the panel's outputs off. */
    squid_err_t (*prepare)(void* context);
    /** Optional. The panel's temperature, which selects the waveform table.
     * Without it, or if it fails, 25 °C is assumed. */
    squid_err_t (*read_temperature)(void* context, int* celsius_out);
} squid_board_t;

/** Display options. Zero-initialise, then set `board`. */
typedef struct {
    const squid_board_t* board; /**< must outlive the display */
    /** The panel's VCOM magnitude; 0: the board's default. */
    int vcom_millivolts;
    /** How long the rails stay up after an update, with VCOM off, so the next
     * one starts sooner. 0: off after each update. */
    uint32_t power_hold_ms;
    int frame_buffer_count; /**< frames rendered ahead (squid_engine_config_t); 0: 3 */
} squid_display_config_t;

/** What an update drives. */
typedef enum {
    SQUID_REFRESH_FAST,    /**< changed pixels, DU: black and white targets only */
    SQUID_REFRESH_PARTIAL, /**< changed pixels, GC16 */
    SQUID_REFRESH_FULL,    /**< every pixel, GC16 */
    SQUID_REFRESH_CLEAR,   /**< every pixel to white, then every pixel to the image */
} squid_refresh_t;

/** What one update did. */
typedef struct {
    squid_refresh_t refresh;     /**< as done: may be more than was asked for */
    squid_update_stats_t update; /**< the engine's figures, for both passes of a CLEAR */
    uint32_t power_on_us;        /**< part of duration_us spent powering up */
    uint32_t duration_us;        /**< the whole call */
    uint32_t filler_frames;      /**< see squid_scan_stats_t.late_frames */
    uint32_t average_frame_us;   /**< of the last pass */
} squid_display_stats_t;

/** The display. */
typedef struct squid_display squid_display_t;

/**
 * Prepares the board and creates everything the display needs. Image-sized
 * buffers go to PSRAM. The panel stays unpowered, and the first update is a
 * SQUID_REFRESH_CLEAR unless squid_display_set_glass() says what it shows.
 */
squid_err_t squid_display_create(const squid_display_config_t* config, squid_display_t** display_out);

/** Powers off and frees everything. NULL is allowed. */
void squid_display_destroy(squid_display_t* display);

/**
 * Shows `image` and returns when it is on the glass. `image` is the whole panel,
 * 4 bits per pixel (width / 2 * height bytes, even pixel in the low nibble,
 * 0 = black, 15 = white), 4-byte aligned.
 *
 * When the glass state is unknown, FAST and PARTIAL become FULL or CLEAR.
 * After an error the glass state is unknown. FAST returns SQUID_ERR_NOT_FOUND
 * when a changed pixel's target is a gray level. `stats_out` may be NULL.
 */
squid_err_t squid_display_update(squid_display_t* display, const uint8_t* image, squid_refresh_t refresh,
                                 squid_display_stats_t* stats_out);

/** Tells the display what the glass shows (same format as an update's image),
 * for example an image left from before a reboot. */
squid_err_t squid_display_set_glass(squid_display_t* display, const uint8_t* image);

/**
 * Ends the hold and powers the panel off. Call it before deep sleep: it waits
 * up to 1 s for a power-off that has to be retried, and returns
 * SQUID_ERR_POWER if the rails may still be up.
 */
squid_err_t squid_display_power_off(squid_display_t* display);

/**
 * Measures the panel's VCOM and drives it from now on. `millivolts_out`
 * receives the magnitude: store it and pass it to squid_display_create() at the
 * next start. On an error the old VCOM is kept. Takes several seconds and can
 * fade the image, so the next update is a SQUID_REFRESH_CLEAR.
 * SQUID_ERR_UNSUPPORTED when the board's power functions cannot measure it.
 */
squid_err_t squid_display_calibrate_vcom(squid_display_t* display, int* millivolts_out);

/** The scan timing in use. */
const squid_scan_timing_t* squid_display_timing(const squid_display_t* display);

#ifdef __cplusplus
}
#endif
