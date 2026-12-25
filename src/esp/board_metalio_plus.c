/*
 * squid: Metalio E-Ink4-Plus board. See squid_board_metalio_plus.h for the
 * pin map.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/boards/squid_board_metalio_plus.h"
#include "squid/squid_metalio_waveforms.h"

#include <string.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "squid/squid_tps65185.h"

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

/* Output levels when the board drives the expander itself: screen and radio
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

struct squid_metalio_plus {
    squid_metalio_plus_config_t config;
    bool owns_i2c_bus;
    i2c_master_dev_handle_t expander;   /* NULL when the application drives it */
    i2c_master_dev_handle_t power_chip_device; /* NULL when the application gives access */
    squid_tps65185_t power_chip;
    uint16_t expander_output_levels;    /* last asked for, when we drive it */
    bool expander_outputs_written;      /* the last write of them reported success */
    squid_tps65185_power_t* power;      /* rails, VCOM and the safety timer */
    squid_board_t description;          /* see squid_metalio_plus_describe() */
};

static squid_err_t create_power(void* context, const squid_power_options_t* options, squid_board_ops_t* power_out);
static squid_err_t get_waveforms(void* context, squid_display_waveforms_t* waveforms_out);

/* ------------------------------------------------------------------------- */
/* Expander                                                                   */
/* ------------------------------------------------------------------------- */

/* Writes a 16-bit register pair of the expander (port 0 low byte, port 1 high). */
static squid_err_t write_expander_register(squid_metalio_plus_t* board, uint8_t register_address,
                                         uint16_t value) {
    uint8_t message[3] = {register_address, (uint8_t)(value & 0xFFu), (uint8_t)(value >> 8)};
    esp_err_t result = i2c_master_transmit(board->expander, message, sizeof(message), I2C_TIMEOUT_MS);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/* Sets the output bits in `mask` to `values`, through the application's function if
 * it gave one. Writes only when a level changes, or when the last write
 * failed: that one may have taken effect or not, so the levels are unknown. */
static squid_err_t set_expander_outputs(squid_metalio_plus_t* board, uint16_t mask, uint16_t values) {
    if (board->config.expander_set_outputs) {
        return board->config.expander_set_outputs(board->config.expander_context, mask, values);
    }
    uint16_t next_levels = (uint16_t)((board->expander_output_levels & ~mask) | (values & mask));
    if (board->expander_outputs_written && next_levels == board->expander_output_levels) return SQUID_OK;
    board->expander_output_levels = next_levels;
    squid_err_t result = write_expander_register(board, EXPANDER_REGISTER_OUTPUT, next_levels);
    board->expander_outputs_written = result == SQUID_OK;
    return result;
}

/* Reads all 16 input bits, through the application's function if it gave one. */
static squid_err_t read_expander_inputs(squid_metalio_plus_t* board, uint16_t* inputs_out) {
    if (board->config.expander_read_inputs) {
        return board->config.expander_read_inputs(board->config.expander_context, inputs_out);
    }
    uint8_t register_address = EXPANDER_REGISTER_INPUT;
    uint8_t bytes[2] = {0, 0};
    esp_err_t result = i2c_master_transmit_receive(board->expander, &register_address, 1, bytes,
                                                   sizeof(bytes), I2C_TIMEOUT_MS);
    if (result != ESP_OK) return SQUID_ERR_IO;
    *inputs_out = (uint16_t)(bytes[0] | (bytes[1] << 8));
    return SQUID_OK;
}

/* squid_tps65185_power_config_t.set_control_lines */
static squid_err_t set_power_chip_lines(void* context, bool wakeup, bool power_up, bool vcom) {
    uint16_t values = (uint16_t)((wakeup ? SQUID_METALIO_PLUS_EXPANDER_WAKEUP : 0) |
                                 (power_up ? SQUID_METALIO_PLUS_EXPANDER_PWRUP : 0) |
                                 (vcom ? SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL : 0));
    return set_expander_outputs(context, SQUID_METALIO_PLUS_EXPANDER_POWER_CHIP_LINES, values);
}

/* squid_tps65185_power_config_t.read_power_good */
static squid_err_t read_power_good(void* context, bool* power_good_out) {
    uint16_t inputs = 0;
    squid_err_t result = read_expander_inputs(context, &inputs);
    *power_good_out = result == SQUID_OK && (inputs & SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD);
    return result;
}

/* Our own expander setup: levels first, then directions, so no output glitches
 * while it turns from input into output. */
static squid_err_t take_over_expander(squid_metalio_plus_t* board) {
    board->expander_output_levels = EXPANDER_BOOT_LEVELS;
    squid_err_t result = write_expander_register(board, EXPANDER_REGISTER_OUTPUT, EXPANDER_BOOT_LEVELS);
    board->expander_outputs_written = result == SQUID_OK;
    if (result == SQUID_OK) result = write_expander_register(board, EXPANDER_REGISTER_POLARITY, 0);
    if (result == SQUID_OK) {
        result = write_expander_register(board, EXPANDER_REGISTER_DIRECTION,
                                         (uint16_t)~EXPANDER_OUTPUTS);
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* Panel output pins                                                          */
/* ------------------------------------------------------------------------- */

/* Output with the input left on, so the level can be read back. */
static void drive_low(int gpio_number) {
    gpio_hold_dis((gpio_num_t)gpio_number);
    gpio_reset_pin((gpio_num_t)gpio_number);
    gpio_set_direction((gpio_num_t)gpio_number, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_level((gpio_num_t)gpio_number, 0);
}

/* squid_tps65185_power_config_t.set_output_enable: XOE and MODE follow
 * `enabled` together; the panel border drive stays off. */
static void set_output_enable(void* context, bool enabled) {
    (void)context;
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_BORDER, 0);
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE, enabled ? 1 : 0);
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_MODE, enabled ? 1 : 0);
}

/* ------------------------------------------------------------------------- */
/* Public                                                                     */
/* ------------------------------------------------------------------------- */

/* Sets up register access to the power chip and the expander: the application's
 * functions where it gave them, otherwise devices on the I2C bus. */
static squid_err_t create_i2c_devices(squid_metalio_plus_t* board) {
    bool application_reaches_power_chip = board->config.power_chip_read_register != NULL;
    bool application_drives_expander = board->config.expander_set_outputs != NULL;
    if (application_reaches_power_chip) {
        board->power_chip = (squid_tps65185_t){
            .context = board->config.power_chip_context,
            .read_register = board->config.power_chip_read_register,
            .write_register = board->config.power_chip_write_register,
        };
    }
    /* The application reaches both chips: the board needs no I2C of its own. */
    if (application_reaches_power_chip && application_drives_expander) return SQUID_OK;

    if (!board->config.i2c_bus) {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = -1,
            .sda_io_num = SQUID_METALIO_PLUS_GPIO_I2C_SDA,
            .scl_io_num = SQUID_METALIO_PLUS_GPIO_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        gpio_hold_dis((gpio_num_t)SQUID_METALIO_PLUS_GPIO_I2C_SDA);
        gpio_hold_dis((gpio_num_t)SQUID_METALIO_PLUS_GPIO_I2C_SCL);
        if (i2c_new_master_bus(&bus_config, &board->config.i2c_bus) != ESP_OK) return SQUID_ERR_IO;
        board->owns_i2c_bus = true;
    }
    i2c_device_config_t device_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SQUID_TPS65185_I2C_ADDRESS,
        .scl_speed_hz = SQUID_METALIO_PLUS_I2C_HZ,
    };
    if (!application_reaches_power_chip) {
        if (i2c_master_bus_add_device(board->config.i2c_bus, &device_config,
                                      &board->power_chip_device) != ESP_OK) {
            return SQUID_ERR_IO;
        }
        board->power_chip = squid_tps65185_on_i2c_device(board->power_chip_device);
    }
    if (!application_drives_expander) {
        device_config.device_address = SQUID_METALIO_PLUS_EXPANDER_ADDRESS;
        if (i2c_master_bus_add_device(board->config.i2c_bus, &device_config, &board->expander) != ESP_OK) {
            return SQUID_ERR_IO;
        }
    }
    return SQUID_OK;
}

squid_err_t squid_metalio_plus_create(const squid_metalio_plus_config_t* config,
                                  squid_metalio_plus_t** board_out) {
    if (!config || !board_out) return SQUID_ERR_ARG;
    if (!config->expander_set_outputs != !config->expander_read_inputs) return SQUID_ERR_ARG;
    if (!config->power_chip_read_register != !config->power_chip_write_register) return SQUID_ERR_ARG;
    *board_out = NULL;
    squid_metalio_plus_t* board = heap_caps_calloc(1, sizeof(*board), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!board) return SQUID_ERR_NO_MEM;
    board->config = *config;
    if (!board->config.vcom_millivolts) {
        board->config.vcom_millivolts = SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS;
        ESP_LOGW(TAG, "no VCOM given: using %d mV. VCOM differs per panel: calibrate it and store the result",
                 board->config.vcom_millivolts);
    }

    /* Outputs disabled before anything else. */
    drive_low(SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE);
    drive_low(SQUID_METALIO_PLUS_GPIO_MODE);
    drive_low(SQUID_METALIO_PLUS_GPIO_BORDER);

    squid_err_t result = create_i2c_devices(board);
    if (result != SQUID_OK) goto failed;
    if (board->expander) {
        result = take_over_expander(board);
        if (result != SQUID_OK) {
            ESP_LOGE(TAG, "port expander not found at 0x%02X", SQUID_METALIO_PLUS_EXPANDER_ADDRESS);
            goto failed;
        }
    }
    /* Switches the power chip off first: the expander may still hold it on
     * from before a reset. */
    squid_tps65185_power_config_t power_config = {
        .chip = board->power_chip,
        .context = board,
        .set_control_lines = set_power_chip_lines,
        .read_power_good = read_power_good,
        .set_output_enable = set_output_enable,
        .up_sequence_order = POWER_UP_RAIL_ORDER,
        .up_sequence_delays = POWER_UP_RAIL_DELAYS,
        .wakeup_settle_ms = WAKEUP_SETTLE_MS,
        .output_disable_us = OUTPUT_DISABLE_BEFORE_RAILS_US,
        .vcom_millivolts = board->config.vcom_millivolts,
        .power_on_limit_ms = board->config.power_on_limit_ms,
    };
    result = squid_tps65185_power_create(&power_config, &board->power);
    if (result != SQUID_OK) goto failed;
    board->description = (squid_board_t){
        .panel = squid_metalio_plus_panel(),
        .pins = squid_metalio_plus_scan_pins(),
        .packing = SQUID_METALIO_PLUS_PACKING,
        .context = board,
        .create_power = create_power,
        .get_waveforms = get_waveforms,
    };

    *board_out = board;
    return SQUID_OK;

failed:
    squid_metalio_plus_destroy(board);
    return result;
}

void squid_metalio_plus_destroy(squid_metalio_plus_t* board) {
    if (!board) return;
    squid_tps65185_power_destroy(board->power);
    if (board->expander) i2c_master_bus_rm_device(board->expander);
    if (board->power_chip_device) i2c_master_bus_rm_device(board->power_chip_device);
    if (board->owns_i2c_bus) i2c_del_master_bus(board->config.i2c_bus);
    heap_caps_free(board);
}

/* squid_board_t.create_power: the board's own supply, which outlives the display. */
static squid_err_t create_power(void* context, const squid_power_options_t* options, squid_board_ops_t* power_out) {
    squid_metalio_plus_t* board = context;
    if (!board->config.power_on_limit_ms) squid_tps65185_power_set_limit(board->power, options->power_on_limit_ms);
    *power_out = squid_tps65185_power_board_ops(board->power);
    if (!options->vcom_millivolts) return SQUID_OK;
    return squid_tps65185_power_set_vcom_millivolts(board->power, options->vcom_millivolts);
}

/* squid_board_t.get_waveforms */
static squid_err_t get_waveforms(void* context, squid_display_waveforms_t* waveforms_out) {
    (void)context;
    squid_metalio_waveforms_init();
    waveforms_out->full = squid_waveform_metalio();
    waveforms_out->partial = squid_waveform_metalio_fast();
    return SQUID_OK;
}

const squid_board_t* squid_metalio_plus_describe(const squid_metalio_plus_t* board) {
    return &board->description;
}

squid_board_ops_t squid_metalio_plus_board_ops(squid_metalio_plus_t* board) {
    return squid_tps65185_power_board_ops(board->power);
}

squid_tps65185_power_t* squid_metalio_plus_power(squid_metalio_plus_t* board) {
    return board ? board->power : NULL;
}

const squid_panel_timing_t* squid_metalio_plus_panel(void) { return &squid_panel_ED047TC2_1216; }

squid_scan_pins_t squid_metalio_plus_scan_pins(void) {
    squid_scan_pins_t pins;
    memset(&pins, 0, sizeof(pins));
    for (int bit = 0; bit < 8; bit++) pins.data_gpios[bit] = SQUID_METALIO_PLUS_GPIO_DATA_0 + bit;
    for (int bit = 8; bit < SQUID_SCAN_MAX_DATA_PINS; bit++) pins.data_gpios[bit] = -1;
    pins.pixel_clock_gpio = SQUID_METALIO_PLUS_GPIO_PIXEL_CLOCK;
    pins.latch_enable_gpio = SQUID_METALIO_PLUS_GPIO_LATCH_ENABLE;
    pins.start_line_gpio = SQUID_METALIO_PLUS_GPIO_START_LINE;
    pins.gate_start_gpio = SQUID_METALIO_PLUS_GPIO_GATE_START;
    pins.gate_clock_gpio = SQUID_METALIO_PLUS_GPIO_GATE_CLOCK;
    return pins;
}
