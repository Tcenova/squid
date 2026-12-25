/** @file
 * SQUID: Metalio E-Ink4-Plus board, revision 1.3/1.4 (ESP32-S31, 1216 x 684).
 *
 *   Panel bus     D0..D7 GPIO8..15 (the S31's direct LCD data pads)
 *                 XCL GPIO16, XLE GPIO17, XSTL GPIO4, SPV GPIO35, CKV GPIO40
 *   Outputs       XOE GPIO18, MODE GPIO19 (driven together), BORDER GPIO37
 *   I2C           SDA GPIO0, SCL GPIO1, 400 kHz
 *   TCA9555 0x20  port expander; carries the TPS65185 control lines, the
 *                 screen and radio rails, keys, touch reset, power switch
 *   TPS65185 0x68 panel power; answers only while the radio rail is on
 *
 * squid_tps65185_power.h describes the power sequence and the safety timer.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid/squid_board.h"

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

/** VCOM driven until the panel's own is known. */
#define SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS 1200

/**
 * The board, for squid_display_create(). To use the parts directly, call its
 * `prepare`, then its `create_power`; the `context` of the power functions is
 * a squid_tps65185_power_t. The board drives the I2C bus and the port expander
 * itself, and there can be one of it.
 */
extern const squid_board_t squid_board_metalio_plus;

#ifdef __cplusplus
}
#endif
