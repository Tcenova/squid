/** @file
 * squid: Metalio E-Ink4-Plus board (ESP32-S31, 1216 x 684 glass the vendor
 * calls ED047TC2_1216 or E0470A14-AF, see src/core/panels.c).
 *
 * Board facts, from the vendor firmware's board config
 * (main/boards/metalio-e-ink4-plus/config.h, board rev 1.3/1.4), checked on the
 * device:
 *
 *   Panel bus     D0..D7 GPIO8..15 (the S31's direct LCD data pads)
 *                 XCL GPIO16, XLE GPIO17, XSTL GPIO4, SPV GPIO35, CKV GPIO40
 *   Outputs       XOE GPIO18, MODE GPIO19 (driven together), BORDER GPIO37
 *   I2C           SDA GPIO0, SCL GPIO1, 400 kHz
 *   TCA9555 0x20  port expander; carries the TPS65185 control lines, the
 *                 screen and radio rails, keys, touch reset, power switch
 *   TPS65185 0x68 panel power; answers only while the radio rail is on
 *                 (seen on the device; the vendor does not document it)
 *
 * Power sequence (the vendor firmware's): WAKEUP high,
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
#include "squid/squid_tps65185_power.h"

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
     * and touch out of reset.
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
    uint32_t power_on_limit_ms; /**< see squid_tps65185_power_config_t; 0: 10 s */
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

/** The board's panel power: VCOM setting and calibration, status, chip probe
 * (squid_tps65185_power.h). Valid until destroy. */
squid_tps65185_power_t* squid_metalio_plus_power(squid_metalio_plus_t* board);

#ifdef __cplusplus
}
#endif
