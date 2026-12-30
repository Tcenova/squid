/** @file
 * SQUID: a board description, for squid_display_create() (squid_display.h).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_power.h"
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
typedef struct squid_board {
    const squid_panel_timing_t* panel; /**< a preset (squid_timing.h) or the board's own.
                                        * The width must be a multiple of 32, and
                                        * width x height of 64. */
    squid_scan_pins_t pins;            /**< where the panel signals are wired */
    squid_code_packing_t packing;      /**< pixel order on the data bus */

    void* context; /**< passed to the functions below */
    /**
     * Creates the panel's power supply, with the panel unpowered, and fills in
     * its functions: from a power chip driver (squid_tps65185_create_ops()) or
     * the board's own. power_on, power_off and set_output_enable are required.
     * Called once, by squid_display_create(); the display calls `destroy`.
     * Return an error if the supply cannot drive the VCOM asked for. On an
     * error, leave the panel unpowered and free everything: `destroy` is not
     * called.
     */
    squid_err_t (*create_power)(void* context, const squid_power_options_t* options,
                                squid_power_ops_t* power_out);
    /** The waveforms to drive with. Called once, by squid_display_create(). */
    squid_err_t (*get_waveforms)(void* context, squid_display_waveforms_t* waveforms_out);
    /** Optional. Called first by squid_display_create(): makes the power supply
     * reachable and switches the panel's outputs off. */
    squid_err_t (*prepare)(void* context);
    /** Optional. The panel's temperature, which selects the waveform table.
     * Called with the panel powered. Without it, or until a reading succeeds,
     * 25 °C is assumed; after that a failed reading keeps the last good one. */
    squid_err_t (*read_temperature)(void* context, int* celsius_out);
} squid_board_t;

#ifdef __cplusplus
}
#endif
