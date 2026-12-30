/*
 * SQUID: Metalio E-Ink4-Plus board. See squid_board_metalio_plus.h for the
 * pin map.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid_board_metalio_plus.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "squid/squid_metalio_waveforms.h"
#include "squid/squid_tps65185_i2c.h"
#include "squid/squid_tps65185_power.h"

static const char* TAG = "squid_metalio";

/* TCA9555 registers (each a 16-bit pair: port 0 then port 1). */
#define EXPANDER_REGISTER_INPUT 0
#define EXPANDER_REGISTER_OUTPUT 2
#define EXPANDER_REGISTER_POLARITY 4
#define EXPANDER_REGISTER_DIRECTION 6 /* 1 = input */

/* Expander bits driven as outputs; the others are inputs (keys, power good). */
#define EXPANDER_OUTPUTS                                                                   \
    (SQUID_METALIO_PLUS_EXPANDER_POWER_CHIP_LINES | SQUID_METALIO_PLUS_EXPANDER_MOTOR |         \
     SQUID_METALIO_PLUS_EXPANDER_AMPLIFIER | SQUID_METALIO_PLUS_EXPANDER_SCREEN_POWER |         \
     SQUID_METALIO_PLUS_EXPANDER_TOUCH_RESET | SQUID_METALIO_PLUS_EXPANDER_POWER_PULSE |        \
     SQUID_METALIO_PLUS_EXPANDER_RADIO_POWER)

/* Output levels after prepare(): screen and radio
 * rails on (the power chip does not answer without the radio rail), touch out
 * of reset, everything else off. */
#define EXPANDER_BOOT_LEVELS                                                               \
    (SQUID_METALIO_PLUS_EXPANDER_SCREEN_POWER | SQUID_METALIO_PLUS_EXPANDER_RADIO_POWER |       \
     SQUID_METALIO_PLUS_EXPANDER_TOUCH_RESET)

#define I2C_TIMEOUT_MS 20

/* TPS65185 power-up sequence (UPSEQ0, UPSEQ1). */
#define POWER_UP_RAIL_ORDER 0xE4
#define POWER_UP_RAIL_DELAYS 0x55
/* From WAKEUP to the first I2C access. */
#define WAKEUP_SETTLE_MS 50
/* XOE must be low at least this long before the rails drop (E0470A14-AF, 6.1). */
#define OUTPUT_DISABLE_BEFORE_RAILS_US 12

static i2c_master_dev_handle_t expander;
static i2c_master_dev_handle_t power_chip;
static uint16_t expander_output_levels; /* last asked for */
static bool expander_outputs_written;   /* the last write of them reported success */

/* ------------------------------------------------------------------------- */
/* Expander                                                                   */
/* ------------------------------------------------------------------------- */

/* Writes a 16-bit register pair of the expander (port 0 low byte, port 1 high). */
static squid_err_t write_expander_register(uint8_t register_address, uint16_t value) {
    uint8_t message[3] = {register_address, (uint8_t)(value & 0xFFu), (uint8_t)(value >> 8)};
    esp_err_t result = i2c_master_transmit(expander, message, sizeof(message), I2C_TIMEOUT_MS);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/* Sets the output bits in `mask` to `values`. Writes only when a level changes,
 * or when the last write failed: that one may have taken effect or not, so the
 * levels are unknown. */
static squid_err_t set_expander_outputs(uint16_t mask, uint16_t values) {
    uint16_t next_levels = (uint16_t)((expander_output_levels & ~mask) | (values & mask));
    if (expander_outputs_written && next_levels == expander_output_levels) return SQUID_OK;
    expander_output_levels = next_levels;
    squid_err_t result = write_expander_register(EXPANDER_REGISTER_OUTPUT, next_levels);
    expander_outputs_written = result == SQUID_OK;
    return result;
}

/* Levels first, then directions, so no output glitches while it turns from
 * input into output. */
static squid_err_t set_up_expander(void) {
    expander_outputs_written = false;
    squid_err_t result = set_expander_outputs(0xFFFF, EXPANDER_BOOT_LEVELS);
    if (result == SQUID_OK) result = write_expander_register(EXPANDER_REGISTER_POLARITY, 0);
    if (result == SQUID_OK) {
        result = write_expander_register(EXPANDER_REGISTER_DIRECTION, (uint16_t)~EXPANDER_OUTPUTS);
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* Power chip                                                                 */
/* ------------------------------------------------------------------------- */

/* squid_tps65185_power_config_t.set_control_lines */
static squid_err_t set_power_chip_lines(void* context, bool wakeup, bool power_up, bool vcom) {
    (void)context;
    uint16_t values = (uint16_t)((wakeup ? SQUID_METALIO_PLUS_EXPANDER_WAKEUP : 0) |
                                 (power_up ? SQUID_METALIO_PLUS_EXPANDER_PWRUP : 0) |
                                 (vcom ? SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL : 0));
    return set_expander_outputs(SQUID_METALIO_PLUS_EXPANDER_POWER_CHIP_LINES, values);
}

/* squid_tps65185_power_config_t.read_power_good */
static squid_err_t read_power_good(void* context, bool* power_good_out) {
    (void)context;
    uint8_t register_address = EXPANDER_REGISTER_INPUT;
    uint8_t inputs[2] = {0, 0};
    esp_err_t result =
        i2c_master_transmit_receive(expander, &register_address, 1, inputs, sizeof(inputs), I2C_TIMEOUT_MS);
    *power_good_out = result == ESP_OK && (inputs[0] & SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/* squid_tps65185_power_config_t.set_output_enable */
static squid_err_t set_output_enable(void* context, bool enabled) {
    (void)context;
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE, enabled ? 1 : 0);
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_MODE, enabled ? 1 : 0);
    return SQUID_OK;
}

/* squid_board_t.create_power */
static squid_err_t create_power(void* context, const squid_power_options_t* options, squid_power_ops_t* power_out) {
    (void)context;
    if (!options->vcom_millivolts) {
        ESP_LOGW(TAG, "no VCOM given: using %d mV. VCOM differs per panel: calibrate it and store the result",
                 SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS);
    }
    const squid_tps65185_power_config_t config = {
        .chip = squid_tps65185_on_i2c_device(power_chip),
        .set_control_lines = set_power_chip_lines,
        .read_power_good = read_power_good,
        .set_output_enable = set_output_enable,
        .up_sequence_order = POWER_UP_RAIL_ORDER,
        .up_sequence_delays = POWER_UP_RAIL_DELAYS,
        .wakeup_settle_ms = WAKEUP_SETTLE_MS,
        .output_disable_us = OUTPUT_DISABLE_BEFORE_RAILS_US,
        .vcom_millivolts = SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS,
    };
    return squid_tps65185_create_ops(&config, options, power_out);
}

/* ------------------------------------------------------------------------- */
/* Board                                                                      */
/* ------------------------------------------------------------------------- */

/* Output with the input left on, so the level can be read back. */
static void drive_low(int gpio_number) {
    gpio_hold_dis((gpio_num_t)gpio_number);
    gpio_reset_pin((gpio_num_t)gpio_number);
    gpio_set_direction((gpio_num_t)gpio_number, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_level((gpio_num_t)gpio_number, 0);
}

/* Creates the I2C bus with both chips on it, the first time. */
static squid_err_t create_i2c_devices(void) {
    static i2c_master_bus_handle_t bus;
    if (!bus) {
        const i2c_master_bus_config_t bus_config = {
            .i2c_port = -1,
            .sda_io_num = SQUID_METALIO_PLUS_GPIO_I2C_SDA,
            .scl_io_num = SQUID_METALIO_PLUS_GPIO_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        gpio_hold_dis((gpio_num_t)SQUID_METALIO_PLUS_GPIO_I2C_SDA);
        gpio_hold_dis((gpio_num_t)SQUID_METALIO_PLUS_GPIO_I2C_SCL);
        if (i2c_new_master_bus(&bus_config, &bus) != ESP_OK) return SQUID_ERR_IO;
    }
    i2c_device_config_t device_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SQUID_TPS65185_I2C_ADDRESS,
        .scl_speed_hz = SQUID_METALIO_PLUS_I2C_HZ,
    };
    if (!power_chip && i2c_master_bus_add_device(bus, &device_config, &power_chip) != ESP_OK) return SQUID_ERR_IO;
    device_config.device_address = SQUID_METALIO_PLUS_EXPANDER_ADDRESS;
    if (!expander && i2c_master_bus_add_device(bus, &device_config, &expander) != ESP_OK) return SQUID_ERR_IO;
    return SQUID_OK;
}

/* squid_board_t.prepare: outputs disabled before anything else. */
static squid_err_t prepare(void* context) {
    (void)context;
    drive_low(SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE);
    drive_low(SQUID_METALIO_PLUS_GPIO_MODE);
    drive_low(SQUID_METALIO_PLUS_GPIO_BORDER);
    squid_err_t result = create_i2c_devices();
    if (result != SQUID_OK) return result;
    result = set_up_expander();
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "port expander not found at 0x%02X", SQUID_METALIO_PLUS_EXPANDER_ADDRESS);
    }
    return result;
}

/* squid_board_t.get_waveforms */
static squid_err_t get_waveforms(void* context, squid_display_waveforms_t* waveforms_out) {
    (void)context;
    squid_metalio_waveforms_init();
    waveforms_out->full = squid_waveform_metalio();
    waveforms_out->partial = squid_waveform_metalio_fast();
    return SQUID_OK;
}

const squid_board_t squid_board_metalio_plus = {
    .panel = &squid_panel_ED047TC2_1216,
    .pins =
        {
            .data_gpios = {SQUID_METALIO_PLUS_GPIO_DATA_0, SQUID_METALIO_PLUS_GPIO_DATA_0 + 1,
                           SQUID_METALIO_PLUS_GPIO_DATA_0 + 2, SQUID_METALIO_PLUS_GPIO_DATA_0 + 3,
                           SQUID_METALIO_PLUS_GPIO_DATA_0 + 4, SQUID_METALIO_PLUS_GPIO_DATA_0 + 5,
                           SQUID_METALIO_PLUS_GPIO_DATA_0 + 6, SQUID_METALIO_PLUS_GPIO_DATA_0 + 7},
            .pixel_clock_gpio = SQUID_METALIO_PLUS_GPIO_PIXEL_CLOCK,
            .latch_enable_gpio = SQUID_METALIO_PLUS_GPIO_LATCH_ENABLE,
            .start_line_gpio = SQUID_METALIO_PLUS_GPIO_START_LINE,
            .gate_start_gpio = SQUID_METALIO_PLUS_GPIO_GATE_START,
            .gate_clock_gpio = SQUID_METALIO_PLUS_GPIO_GATE_CLOCK,
        },
    .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
    .create_power = create_power,
    .get_waveforms = get_waveforms,
    .prepare = prepare,
};
