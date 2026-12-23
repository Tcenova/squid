/** @file
 * squid: what a board must provide besides the scan signals.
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
 * On any scan error, call power_off() straight away: a panel left powered
 * without scanning sits at a DC voltage, which can damage it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Panel power and output-enable control, provided by a board. */
typedef struct {
    void* context; /**< passed to every function */

    /** Brings up the panel rails and VCOM. Leaves the outputs disabled. */
    squid_err_t (*power_on)(void* context);

    /** Disables the outputs, then drops VCOM and the rails. Always safe to
     * call. An error means the rails may still be up: call it again, or cut
     * the supply another way (a board may also keep trying by itself; see
     * squid_tps65185_power_is_powered). */
    squid_err_t (*power_off)(void* context);

    /** XOE and MODE together. */
    void (*set_output_enable)(void* context, bool enabled);

    /** Checks that the panel is powered and that the power supply has had no
     * fault since the last check. Returns SQUID_OK, or SQUID_ERR_POWER after
     * powering the panel off. Call it before and after each update: an error
     * after one means it may have been driven wrongly, so treat it like a
     * failed update (see squid_engine_update). May be NULL if the board
     * cannot tell. It may clear the power chip's latched status bits, so do
     * not call it while a VCOM measurement is running. */
    squid_err_t (*check_power)(void* context);
} squid_board_ops_t;

#ifdef __cplusplus
}
#endif
