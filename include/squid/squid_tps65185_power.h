/** @file
 * SQUID: panel power from a TI TPS65185 (ESP-IDF only).
 *
 * Everything a board with this chip needs beyond its wiring: the power-up and
 * power-down sequences with retries, the fault check, a time limit on staying
 * powered, and VCOM measurement and calibration. The board supplies register
 * access (squid_tps65185.h) and three functions for the lines around the chip.
 *
 * Power-up: WAKEUP high, wait, write the rail sequence, raise PWRUP and
 * VCOM_CTRL, wait for PWR_GOOD, enable all rails, write VCOM, wait until every
 * rail reports good. Power-down: outputs off, a short wait, VCOM_CTRL and PWRUP
 * low, 1 ms, WAKEUP low.
 *
 * Safety: control lines behind an I/O expander keep their state through an
 * ESP32 reset, so a crash while powered would leave the rails and VCOM on with
 * no scan. Creating the object therefore switches the chip off first, and a
 * timer switches it off if it stays on longer than `power_on_limit_ms`.
 *
 * Holding the rails between updates saves the power-up time (most of it is
 * the wait after WAKEUP). Switch VCOM off meanwhile with
 * squid_tps65185_power_set_vcom_enabled(), so no voltage sits on the glass.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_power.h"
#include "squid_tps65185.h"
#include "squid_vcom.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * VCOM calibration: estimates the panel's VCOM from kick-back drift (see
 * squid_vcom.h for the method). For each start level: drive VCOM there and scan
 * `charge_frames` null frames so the backplane charges to it, read it (the
 * point's start), float VCOM for `float_frames` null frames and read again
 * (the drift). A line through the points crosses zero drift at the panel's
 * VCOM. Null frames drive no pixel, so the image is not redrawn, but a
 * floating backplane can fade it a little: redraw the screen afterwards.
 */
typedef struct {
    int start_levels_millivolts[SQUID_VCOM_MAX_DRIFT_POINTS]; /**< VCOM levels to start floats from */
    int level_count;         /**< entries used in start_levels_millivolts (2 or more) */
    int charge_frames;       /**< driven at the start level before its first reading */
    int float_frames;        /**< floating between the two readings of a level */
    int averaging_code;      /**< 0..3: 1, 2, 4 or 8 conversions per reading */
    int frame_limit;         /**< null frames one reading may take before it fails */
    int minimum_millivolts;  /**< accepted estimate range: a plausibility check, */
    int maximum_millivolts;  /**< not a panel spec (the TPS65185 drives 0-5.11 V) */
    /** Worst crossing_error_millivolts accepted (squid_vcom_estimate_t): how far
     * a point may be from the line, as an error of the estimate. */
    int maximum_crossing_error_millivolts;
} squid_tps65185_vcom_calibration_config_t;

/** How the chip is wired, and what to drive. Zero-initialise, then set the
 * fields without a default. */
typedef struct {
    squid_tps65185_t chip; /**< register access */
    void* context;         /**< passed to the three functions below */
    /** Drives WAKEUP, PWRUP and VCOM_CTRL. Tried again if it fails. */
    squid_err_t (*set_control_lines)(void* context, bool wakeup, bool power_up, bool vcom);
    /** Reads the PWR_GOOD line. */
    squid_err_t (*read_power_good)(void* context, bool* power_good_out);
    /** Drives the panel's output enables: XOE and MODE together. Returns an
     * error when they may not have changed. */
    squid_err_t (*set_output_enable)(void* context, bool enabled);

    int vcom_millivolts;         /**< VCOM magnitude to drive; required */
    /** The panel is switched off this long after power_on or the last
     * squid_tps65185_power_set_vcom_enabled(); 0: 10 s. */
    uint32_t power_on_limit_ms;
    uint32_t wakeup_settle_ms;   /**< from WAKEUP to the first register access; 0: 50 ms */
    uint32_t output_disable_us;  /**< from outputs off to the rails dropping, from the panel's
                                  * datasheet; 0: 12 us */
    uint8_t up_sequence_order;   /**< UPSEQ0; 0: 0xE4 */
    uint8_t up_sequence_delays;  /**< UPSEQ1; 0: 0x55 */
    /** How measure_vcom calibrates (squid_power_ops_t); NULL:
     * SQUID_TPS65185_VCOM_CALIBRATION_DEFAULTS. Must outlive the object. */
    const squid_tps65185_vcom_calibration_config_t* vcom_calibration;
} squid_tps65185_power_config_t;

/** The panel power: the chip, its lines and the safety timer. */
typedef struct squid_tps65185_power squid_tps65185_power_t;

/** Disables the outputs and switches the chip off, and keeps it so until power_on. */
squid_err_t squid_tps65185_power_create(const squid_tps65185_power_config_t* config,
                                    squid_tps65185_power_t** power_out);
/** Powers off first. NULL is allowed. */
void squid_tps65185_power_destroy(squid_tps65185_power_t* power);

/** The power functions to give a display layer (squid_power.h). Valid until
 * destroy, which stays with the caller. */
squid_power_ops_t squid_tps65185_power_ops(squid_tps65185_power_t* power);

/**
 * For squid_board_t.create_power: creates the object with the display's options
 * and returns its operations, including `destroy`. A VCOM in `options` replaces
 * the one in `config`; the longer power_on_limit_ms counts. For the other
 * functions here, the operations' `context` is the squid_tps65185_power_t.
 */
squid_err_t squid_tps65185_create_ops(const squid_tps65185_power_config_t* config,
                                      const squid_power_options_t* options, squid_power_ops_t* ops_out);

/**
 * Wakes the power chip into standby (no rails, no VCOM), reads its revision
 * and, if `celsius_out` is not NULL, tries a thermistor reading, then puts it
 * back to sleep. For bring-up; never powers the panel. SQUID_ERR_ARG while the
 * panel is powered. `celsius_out` is INT32_MIN when there is no reading.
 */
squid_err_t squid_tps65185_power_probe(squid_tps65185_power_t* power, uint8_t* revision_out,
                                            int* celsius_out);

/**
 * A snapshot of the panel power state, for bring-up and fault diagnosis.
 * Reading it clears the power chip's interrupt registers, so each snapshot
 * shows the events since the previous one.
 */
typedef struct {
    bool power_good_pin;        /**< the power chip's PWR_GOOD line */
    uint8_t enable_register;    /**< ENABLE (0x01) */
    int vcom_millivolts;        /**< from VCOM1/VCOM2 */
    /** VCOM1/VCOM2 as the chip loaded them from its nonvolatile memory at the
     * last wake-up, before SQUID wrote its own value (0: not read yet).
     * If the panel maker programmed the panel's VCOM, it is here. */
    int power_up_vcom_millivolts;
    uint8_t interrupt_1;        /**< INT1 (0x07): bit 6 thermal shutdown, bit 2 UVLO */
    uint8_t interrupt_2;        /**< INT2 (0x08): rail undervoltage and VCOM faults */
    uint8_t power_good_register; /**< PG (0x0F): 0xFA when every rail is good */
} squid_tps65185_power_status_t;

/** Reads a snapshot (clears the power chip's interrupt registers). */
squid_err_t squid_tps65185_power_read_status(squid_tps65185_power_t* power,
                                             squid_tps65185_power_status_t* status_out);

/** True while the rails are, or may still be, up: from a successful
 * power_on until a power_off gets through. A power-off whose writes all fail
 * (the control lines and the chip's STANDBY bit) keeps this true and is retried
 * every 100 ms from the limit timer. */
bool squid_tps65185_power_is_powered(const squid_tps65185_power_t* power);

/**
 * Switches VCOM off or on while the rails stay up. For a display layer that
 * holds the rails between updates:
 *
 *   power_on(), set_output_enable(true), scan,
 *   set_vcom_enabled(false)            outputs off, then VCOM off
 *   ... no update, rails up ...
 *   check_power(), set_vcom_enabled(true), set_output_enable(true), scan, ...
 *
 * power_on leaves VCOM on. Switching off also disables the outputs; switching
 * on leaves them disabled and takes about 2 ms. Each successful call starts
 * the `power_on_limit_ms` time limit again, also when VCOM is already in that
 * state, so the limit must be longer than the hold plus one update.
 *
 * Returns SQUID_ERR_STATE when the panel is not powered. After any other error
 * the panel has been powered off (or that is being retried, see
 * squid_tps65185_power_is_powered).
 */
squid_err_t squid_tps65185_power_set_vcom_enabled(squid_tps65185_power_t* power, bool enabled);

/**
 * Sets the VCOM magnitude to drive (1200 means -1.20 V). Takes effect at
 * once if the panel is powered, otherwise at the next power-up.
 */
squid_err_t squid_tps65185_power_set_vcom_millivolts(squid_tps65185_power_t* power, int millivolts);

/** Result of squid_tps65185_power_measure_vcom(). */
typedef struct {
    int measured_millivolts; /**< the kick-back voltage, as a VCOM magnitude */
    int frames_scanned;      /**< null frames scanned after ACQ until the result was ready */
    uint32_t duration_us;    /**< from ACQ to the result */
} squid_tps65185_vcom_measurement_t;

/**
 * Measures the panel's kick-back voltage with the power chip (TPS65185
 * datasheet section 8.3.7.1; see squid_tps65185_start_kickback_measurement).
 * The panel must be powered with its outputs enabled. Floats VCOM, scans
 * `settle_frames` null frames so the backplane drifts from the driven VCOM
 * to the kick-back level, starts an acquisition averaging 2^averaging_code
 * conversions, and scans null frames in small batches until the result is
 * ready or `frame_limit` more frames have been scanned. Afterwards VCOM is
 * driven again at the configured value: the measurement is only reported; apply it with
 * squid_tps65185_power_set_vcom_millivolts. Nothing is written to the chip's
 * nonvolatile memory.
 */
squid_err_t squid_tps65185_power_measure_vcom(squid_tps65185_power_t* power, int averaging_code,
                                        int settle_frames, int frame_limit,
                                        squid_null_frame_scanner_t scan_null_frames,
                                        void* scanner_context,
                                        squid_tps65185_vcom_measurement_t* measurement_out);

/**
 * Defaults: about 7 s at 85 Hz.
 *
 * The chip reads in 10 mV steps, and 150 floating frames move the backplane only
 * part of the way to the kick-back level, so one step is a larger error in a
 * point's estimate; more float_frames reduce it. The crossing error limit
 * rejects most misreadings but not all: a single wrong reading can still pass
 * with an estimate more than 100 mV off.
 */
#define SQUID_TPS65185_VCOM_CALIBRATION_DEFAULTS                                    \
    {                                                                               \
        .start_levels_millivolts = {1500, 1800, 2100}, .level_count = 3,            \
        .charge_frames = 16, .float_frames = 150, .averaging_code = 3,              \
        .frame_limit = 100, .minimum_millivolts = 1000, .maximum_millivolts = 3000, \
        .maximum_crossing_error_millivolts = 75,                                    \
    }

/** Result of squid_tps65185_power_calibrate_vcom(). */
typedef struct {
    squid_vcom_drift_point_t points[SQUID_VCOM_MAX_DRIFT_POINTS]; /**< one per start level */
    int point_count;              /**< points measured (all levels when it succeeded) */
    squid_vcom_estimate_t estimate; /**< valid when the call returned SQUID_OK */
    uint32_t duration_us;           /**< the whole calibration */
} squid_tps65185_vcom_calibration_t;

/**
 * Runs the calibration. The panel must be powered with its outputs enabled;
 * `config` NULL means the defaults. Returns SQUID_ERR_MEASUREMENT when the
 * points do not make a plausible line, the estimate is out of range or a point
 * is too far from the line. Afterwards VCOM is driven at the value configured
 * before the call, whatever happened: apply the estimate yourself with
 * squid_tps65185_power_set_vcom_millivolts (and store it; nothing is written to
 * the chip's nonvolatile memory).
 */
squid_err_t squid_tps65185_power_calibrate_vcom(squid_tps65185_power_t* power,
                                          const squid_tps65185_vcom_calibration_config_t* config,
                                          squid_null_frame_scanner_t scan_null_frames, void* scanner_context,
                                          squid_tps65185_vcom_calibration_t* calibration_out);

#ifdef __cplusplus
}
#endif
