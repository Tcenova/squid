/** @file
 * SQUID: panel power, as a set of functions. squid_tps65185_power.h implements
 * them for a TPS65185; a board with another supply provides its own.
 *
 * A board owns the panel power supply (high voltage rails and VCOM) and the
 * output-enable lines (XOE for the source drivers, MODE for the gate
 * drivers). The scan backend never touches them.
 *
 * Safe order for one update, which a display layer follows:
 *
 *   power_on()                 rails and VCOM up, outputs still disabled
 *   set_output_enable(true)
 *   ... scan frames ...
 *   set_output_enable(false)
 *   power_off()                outputs are disabled before the rails drop
 *
 * On any scan error, call power_off() straight away, and again if it fails: a panel left powered
 * without scanning sits at a DC voltage, which can damage it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Scans `frame_count` frames of all-hold codes (the null waveform) and
 * returns when they are done. Supplied by the caller, who owns the scan.
 */
typedef squid_err_t (*squid_null_frame_scanner_t)(void* context, int frame_count);

/** Panel power and output-enable control. */
typedef struct {
    void* context; /**< passed to every function */

    /** Brings up the panel rails and VCOM. Leaves the outputs disabled. */
    squid_err_t (*power_on)(void* context);

    /** Disables the outputs, then drops VCOM and the rails. Always safe to
     * call. An error means the rails may still be up: the display calls it
     * again until it succeeds. */
    squid_err_t (*power_off)(void* context);

    /** XOE and MODE together. Returns an error when they may not have changed.
     * An error when enabling fails the update: with the outputs off, a whole
     * waveform would reach nothing and count as shown. After an error when
     * disabling the panel is powered off, not held. */
    squid_err_t (*set_output_enable)(void* context, bool enabled);

    /** Checks that the panel is powered and that the power supply has had no
     * fault since the last check. Returns SQUID_OK, or SQUID_ERR_POWER after
     * powering the panel off. Call it before and after each update: an error
     * after one means it may have been driven wrongly, so treat it like a
     * failed update (see squid_engine_update). May be NULL if the board
     * cannot tell. It may clear the power chip's latched status bits, so do
     * not call it while a VCOM measurement is running. */
    squid_err_t (*check_power)(void* context);

    /* The rest may be NULL. */

    /** Switches VCOM off or on with the rails up, so they can be held between
     * updates. Off also disables the outputs. NULL: the rails are not held. */
    squid_err_t (*set_vcom_enabled)(void* context, bool enabled);
    /** Sets the VCOM magnitude to drive, in millivolts. */
    squid_err_t (*set_vcom_millivolts)(void* context, int millivolts);
    /** Measures the panel's VCOM magnitude without applying it. The panel is
     * powered with its outputs enabled. */
    squid_err_t (*measure_vcom)(void* context, squid_null_frame_scanner_t scan_null_frames,
                                void* scanner_context, int* millivolts_out);
    /** Powers off and frees `context`. NULL: there is nothing to free. */
    void (*destroy)(void* context);
} squid_power_ops_t;

/** What a display asks of a power supply when it creates one. */
typedef struct {
    int vcom_millivolts; /**< VCOM magnitude to drive; 0: the supply's default */
    /** The longest the panel may need power without a break. A supply with a
     * time limit of its own must allow at least this much. */
    uint32_t power_on_limit_ms;
} squid_power_options_t;

#ifdef __cplusplus
}
#endif
