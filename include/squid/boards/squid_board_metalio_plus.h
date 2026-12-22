/** @file
 * squid: Metalio E-Ink4-Plus board (ESP32-S31, ED047TC2_1216 glass).
 *
 * Board facts, from the vendor's config.h for board rev 1.3/1.4 as used by
 * freeink-sdk (libs/hardware/BoardConfig/include/MetalioEInk4PlusBoard.h and
 * libs/hardware/MetalioPlusBoard):
 *
 *   Panel bus     D0..D7 GPIO8..15 (the S31's direct LCD data pads)
 *                 XCL GPIO16, XLE GPIO17, XSTL GPIO4, SPV GPIO35, CKV GPIO40
 *   Outputs       XOE GPIO18, MODE GPIO19 (driven together), BORDER GPIO37
 *   I2C           SDA GPIO0, SCL GPIO1, 400 kHz
 *   TCA9555 0x20  port expander; carries the TPS65185 control lines, the
 *                 screen and radio rails, keys, touch reset, power switch
 *   TPS65185 0x68 panel power; answers only while the radio rail is on
 *                 (measured by freeink)
 *
 * Power sequence (vendor firmware, as reproduced by freeink): WAKEUP high,
 * wait 50 ms, read REVID, write UPSEQ0 = 0xE4 and UPSEQ1 = 0x55, raise PWRUP
 * and VCOM_CTRL, wait for PWR_GOOD, enable all rails, write VCOM, wait for
 * every rail to report good. Power-down: outputs off, at least 12 µs, then
 * VCOM_CTRL and PWRUP low, 1 ms, WAKEUP low.
 *
 * Safety: the expander keeps its outputs through an ESP32 reset, so a crash
 * while powered would leave the rails and VCOM on with no scan. Creating the
 * board therefore switches the power chip off before anything else, and a
 * timer switches it off if it stays on longer than `power_on_limit_ms`.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "driver/i2c_master.h"
#include "squid/squid_board.h"
#include "squid/squid_scan.h"
#include "squid/squid_timing.h"
#include "squid/squid_vcom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GPIOs */
#define SQUID_METALIO_PLUS_GPIO_I2C_SDA 0 /**< I2C data: TPS65185 power chip and TCA9555 expander */
#define SQUID_METALIO_PLUS_GPIO_I2C_SCL 1 /**< I2C clock */
#define SQUID_METALIO_PLUS_GPIO_START_LINE 4 /**< XSTL */
#define SQUID_METALIO_PLUS_GPIO_DATA_0 8     /**< D0..D7 = GPIO8..15 */
#define SQUID_METALIO_PLUS_GPIO_PIXEL_CLOCK 16  /**< XCL */
#define SQUID_METALIO_PLUS_GPIO_LATCH_ENABLE 17 /**< XLE */
#define SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE 18 /**< XOE */
#define SQUID_METALIO_PLUS_GPIO_MODE 19 /**< MODE: gate driver output enable */
#define SQUID_METALIO_PLUS_GPIO_GATE_START 35 /**< SPV */
#define SQUID_METALIO_PLUS_GPIO_BORDER 37 /**< BORDER: panel border drive, held low */
#define SQUID_METALIO_PLUS_GPIO_GATE_CLOCK 40 /**< CKV */

/* I2C */
#define SQUID_METALIO_PLUS_I2C_HZ 400000           /**< I2C clock the board uses for a bus it creates */
#define SQUID_METALIO_PLUS_EXPANDER_ADDRESS 0x20   /**< TCA9555 7-bit address */

/* TCA9555 bits: 0..7 = port 0, 8..15 = port 1. */
#define SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL (1u << 0)    /**< TPS65185 VCOM_CTRL: VCOM amplifier on */
#define SQUID_METALIO_PLUS_EXPANDER_PWRUP (1u << 1)        /**< TPS65185 PWRUP: rails on */
#define SQUID_METALIO_PLUS_EXPANDER_WAKEUP (1u << 2)       /**< TPS65185 WAKEUP: chip out of sleep */
#define SQUID_METALIO_PLUS_EXPANDER_MOTOR (1u << 3)        /**< vibration motor */
#define SQUID_METALIO_PLUS_EXPANDER_AMPLIFIER (1u << 4)    /**< audio amplifier enable */
#define SQUID_METALIO_PLUS_EXPANDER_SCREEN_POWER (1u << 5) /**< screen rail (shared with the camera) */
#define SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD (1u << 7) /**< input */
#define SQUID_METALIO_PLUS_EXPANDER_TOUCH_RESET (1u << 10) /**< high = running */
#define SQUID_METALIO_PLUS_EXPANDER_POWER_PULSE (1u << 11) /**< power-switch pulse, idle low */
#define SQUID_METALIO_PLUS_EXPANDER_RADIO_POWER (1u << 12) /**< radio rail (4G, Bluetooth audio); the power chip answers only with it on */
/** The three power chip control lines. */
#define SQUID_METALIO_PLUS_EXPANDER_POWER_CHIP_LINES                                    \
    (SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL | SQUID_METALIO_PLUS_EXPANDER_PWRUP |           \
     SQUID_METALIO_PLUS_EXPANDER_WAKEUP)

/** Pixel order on the data bus of this board. */
#define SQUID_METALIO_PLUS_PACKING SQUID_PACKING_FIRST_PIXEL_HIGH_BITS

/** VCOM used until the application sets a measured one: a fallback, not this panel's value. */
#define SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS 1200
/** The safety timer switches the panel off after this long powered. */
#define SQUID_METALIO_PLUS_DEFAULT_POWER_ON_LIMIT_MS 10000

/** Board options. Zero-initialise and set only what you need. */
typedef struct {
    /** Bus to use. NULL: the board creates one on GPIO0/1 (and deletes it),
     * unless the application reaches both chips itself (see below). */
    i2c_master_bus_handle_t i2c_bus;

    /**
     * Expander access. The expander also carries keys, touch reset and the
     * power switch, so an application that already drives it passes its own
     * functions here and the board never writes it directly. With NULL the
     * board drives the expander itself, setting the screen and radio rails on
     * and touch out of reset (what freeink does at boot).
     */
    squid_err_t (*expander_set_outputs)(void* context, uint16_t mask, uint16_t values);
    squid_err_t (*expander_read_inputs)(void* context, uint16_t* inputs_out); /**< all 16 input bits */
    void* expander_context; /**< passed to both expander functions */

    /**
     * Power chip (TPS65185) register access, for an application that owns the
     * I2C bus through another driver (for example Arduino Wire behind its own
     * lock). Both NULL: the board adds the chip as a device on `i2c_bus`. With
     * these and the expander functions given, the board uses no I2C itself.
     */
    squid_err_t (*power_chip_read_register)(void* context, uint8_t register_address,
                                          uint8_t* value_out);
    squid_err_t (*power_chip_write_register)(void* context, uint8_t register_address,
                                           uint8_t value); /**< see power_chip_read_register */
    void* power_chip_context; /**< passed to both power chip functions */

    int vcom_millivolts;        /**< 0: SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS */
    uint32_t power_on_limit_ms; /**< 0: SQUID_METALIO_PLUS_DEFAULT_POWER_ON_LIMIT_MS */
} squid_metalio_plus_config_t;

/** The board: power chip, expander lines and the safety timer. */
typedef struct squid_metalio_plus squid_metalio_plus_t;

/** Switches the power chip off, drives XOE/MODE/BORDER low, and keeps it so. */
squid_err_t squid_metalio_plus_create(const squid_metalio_plus_config_t* config,
                                  squid_metalio_plus_t** board_out);
/** Powers off first. */
void squid_metalio_plus_destroy(squid_metalio_plus_t* board);

/** The board operations to give a display layer (squid_board.h). Valid until destroy. */
squid_board_ops_t squid_metalio_plus_board_ops(squid_metalio_plus_t* board);

/** The panel timing preset for this board's glass. */
const squid_panel_timing_t* squid_metalio_plus_panel(void);

/** Scan pin assignment for squid_scan_config_t. */
squid_scan_pins_t squid_metalio_plus_scan_pins(void);

/**
 * Wakes the power chip into standby (no rails, no VCOM), reads its revision
 * and, if `celsius_out` is not NULL, tries a thermistor reading, then puts it
 * back to sleep. For bring-up; never powers the panel.
 */
squid_err_t squid_metalio_plus_probe_power_chip(squid_metalio_plus_t* board, uint8_t* revision_out,
                                            int* celsius_out);

/**
 * A snapshot of the panel power state, for bring-up and fault diagnosis.
 * Reading it clears the power chip's interrupt registers, so each snapshot
 * shows the events since the previous one.
 */
typedef struct {
    bool power_good_pin;        /**< the power chip's PWR_GOOD line, via the expander */
    uint8_t enable_register;    /**< ENABLE (0x01) */
    int vcom_millivolts;        /**< from VCOM1/VCOM2 */
    /** VCOM1/VCOM2 as the chip loaded them from its nonvolatile memory at the
     * last wake-up, before the board wrote its own value (0: not read yet).
     * If the panel maker programmed the panel's VCOM, it is here. */
    int power_up_vcom_millivolts;
    uint8_t interrupt_1;        /**< INT1 (0x07): bit 6 thermal shutdown, bit 2 UVLO */
    uint8_t interrupt_2;        /**< INT2 (0x08): rail undervoltage and VCOM faults */
    uint8_t power_good_register; /**< PG (0x0F): 0xFA when every rail is good */
    bool output_enable_level;   /**< XOE pin as read back */
    bool mode_level;            /**< MODE pin as read back */
} squid_metalio_plus_power_status_t;

/** Reads a snapshot (clears the power chip's interrupt registers). */
squid_err_t squid_metalio_plus_read_power_status(squid_metalio_plus_t* board,
                                             squid_metalio_plus_power_status_t* status_out);

/** True while the rails are, or may still be, up: from a successful
 * power_on until a power_off gets through. A power-off whose writes all fail
 * (expander and the power chip's STANDBY bit) keeps this true and is retried
 * every 100 ms from the limit timer. */
bool squid_metalio_plus_is_powered(const squid_metalio_plus_t* board);

/**
 * Sets the VCOM magnitude to drive (1200 means -1.20 V). Takes effect at
 * once if the panel is powered, otherwise at the next power-up.
 */
squid_err_t squid_metalio_plus_set_vcom_millivolts(squid_metalio_plus_t* board, int millivolts);

/**
 * Scans `frame_count` frames of all-hold codes (the null waveform) and
 * returns when they are done. Supplied by the caller, who owns the scan.
 */
typedef squid_err_t (*squid_null_frame_scanner_t)(void* context, int frame_count);

/** Result of squid_metalio_plus_measure_vcom(). */
typedef struct {
    int measured_millivolts; /**< the kick-back voltage, as a VCOM magnitude */
    int frames_scanned;      /**< null frames scanned after ACQ until the result was ready */
    uint32_t duration_us;    /**< from ACQ to the result */
} squid_metalio_plus_vcom_measurement_t;

/**
 * Measures the panel's kick-back voltage with the power chip (TPS65185
 * datasheet section 8.3.7.1; see squid_tps65185_start_kickback_measurement).
 * The panel must be powered with its outputs enabled. Floats VCOM, scans
 * `settle_frames` null frames so the backplane drifts from the driven VCOM
 * to the kick-back level, starts an acquisition averaging 2^averaging_code
 * conversions, and scans null frames in small batches until the result is
 * ready or `frame_limit` more frames have been scanned. Afterwards VCOM is
 * driven again at the configured value: the measurement is only reported; apply it with
 * squid_metalio_plus_set_vcom_millivolts. Nothing is written to the chip's
 * nonvolatile memory.
 */
squid_err_t squid_metalio_plus_measure_vcom(squid_metalio_plus_t* board, int averaging_code,
                                        int settle_frames, int frame_limit,
                                        squid_null_frame_scanner_t scan_null_frames,
                                        void* scanner_context,
                                        squid_metalio_plus_vcom_measurement_t* measurement_out);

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
    int maximum_residual_millivolts; /**< worst allowed distance of a point from the line */
} squid_metalio_plus_vcom_calibration_config_t;

/**
 * Defaults, about 7 s on the Plus at 85 Hz: the three levels of the first
 * drift test (2026-12-20: +120 / +50 / 0 mV drift, estimate 2076 mV, worst
 * residual 5 mV). 150 floating frames move the backplane about 20 % of the
 * way to the kick-back level, so one 10 mV reading step is about 50 mV of
 * estimate per point; the fit over three points does better. The residual
 * limit is 3 reading steps.
 */
#define SQUID_METALIO_PLUS_VCOM_CALIBRATION_DEFAULTS                                 \
    {                                                                              \
        .start_levels_millivolts = {1500, 1800, 2100}, .level_count = 3,           \
        .charge_frames = 16, .float_frames = 150, .averaging_code = 3,             \
        .frame_limit = 100, .minimum_millivolts = 1000, .maximum_millivolts = 3000, \
        .maximum_residual_millivolts = 30,                                         \
    }

/** Result of squid_metalio_plus_calibrate_vcom(). */
typedef struct {
    squid_vcom_drift_point_t points[SQUID_VCOM_MAX_DRIFT_POINTS]; /**< one per start level */
    int point_count;              /**< points measured (all levels when it succeeded) */
    squid_vcom_estimate_t estimate; /**< valid when the call returned SQUID_OK */
    uint32_t duration_us;           /**< the whole calibration */
} squid_metalio_plus_vcom_calibration_t;

/**
 * Runs the calibration. The panel must be powered with its outputs enabled;
 * `config` NULL means the defaults. Returns SQUID_ERR_MEASUREMENT when the
 * points do not make a plausible line, the estimate is out of range or a point
 * is too far from the line. Afterwards VCOM is driven at the value configured
 * before the call, whatever happened: apply the estimate yourself with
 * squid_metalio_plus_set_vcom_millivolts (and store it; nothing is written to
 * the chip's nonvolatile memory).
 */
squid_err_t squid_metalio_plus_calibrate_vcom(squid_metalio_plus_t* board,
                                          const squid_metalio_plus_vcom_calibration_config_t* config,
                                          squid_null_frame_scanner_t scan_null_frames, void* scanner_context,
                                          squid_metalio_plus_vcom_calibration_t* calibration_out);

#ifdef __cplusplus
}
#endif
