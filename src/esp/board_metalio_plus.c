/*
 * squid: Metalio E-Ink4-Plus board. See squid_board_metalio_plus.h for the
 * pin map, the power sequence and where they come from.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/boards/squid_board_metalio_plus.h"

#include <string.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "squid/squid_tps65185.h"

static const char* TAG = "squid_metalio";

/* TCA9555 registers (each a 16-bit pair: port 0 then port 1). */
#define EXPANDER_REGISTER_INPUT 0
#define EXPANDER_REGISTER_OUTPUT 2
#define EXPANDER_REGISTER_POLARITY 4
#define EXPANDER_REGISTER_DIRECTION 6 /* 1 = input */

/* Expander bits driven as outputs (freeink's list for this board). */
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
#define EXPANDER_WRITE_ATTEMPTS 3

/* Vendor power-up sequence values. */
#define POWER_UP_RAIL_ORDER 0xE4
#define POWER_UP_RAIL_DELAYS 0x55
#define WAKEUP_SETTLE_MS 50
#define POWER_GOOD_TIMEOUT_MS 200
#define POWER_ON_RETRIES 3 /* full power cycles after a failed first attempt */
#define POWER_RETRY_PAUSE_MS 100
/* A power-off that could not be written is tried again this often, from the
 * limit timer, until it gets through. */
#define POWER_OFF_RETRY_MS 100

/* E0470A14-AF section 6.1: XOE low at least 12 µs before the rails drop. */
#define OUTPUT_DISABLE_BEFORE_RAILS_US 12

/* VCOM measurement: null frames scanned between checks for the result
 * (4 frames are about 47 ms on the ED047TC2). */
#define VCOM_MEASUREMENT_FRAMES_PER_POLL 4

struct squid_metalio_plus {
    squid_metalio_plus_config_t config;
    bool owns_i2c_bus;
    i2c_master_dev_handle_t expander;   /* NULL when the application drives it */
    i2c_master_dev_handle_t power_chip_device; /* NULL when the application gives access */
    squid_tps65185_t power_chip;
    uint16_t expander_output_levels;    /* last written, when we drive it */
    SemaphoreHandle_t power_lock;       /* power_on / power_off / the limit timer */
    esp_timer_handle_t power_limit_timer; /* power-on limit, then power-off retries */
    bool powered;                       /* the rails are, or may still be, up */
    bool power_off_failing;             /* the last power-off did not get through */
    bool destroying;                    /* set by destroy: the timer is no longer re-armed */
    int64_t power_timer_due_us;         /* when the armed timer is due (a callback that
                                           waited on the lock past a re-arm sees it is early) */
    int power_up_vcom_millivolts;       /* VCOM the chip loaded at the last wake-up */
};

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
 * it gave one. Writes only when a level changes. */
static squid_err_t set_expander_outputs(squid_metalio_plus_t* board, uint16_t mask, uint16_t values) {
    if (board->config.expander_set_outputs) {
        return board->config.expander_set_outputs(board->config.expander_context, mask, values);
    }
    uint16_t next_levels = (uint16_t)((board->expander_output_levels & ~mask) | (values & mask));
    if (next_levels == board->expander_output_levels) return SQUID_OK;
    squid_err_t result = write_expander_register(board, EXPANDER_REGISTER_OUTPUT, next_levels);
    if (result == SQUID_OK) board->expander_output_levels = next_levels;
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

/* Sets the three power chip lines, retrying: a lost write while powering down
 * would leave VCOM on the glass. */
static squid_err_t set_power_chip_lines(squid_metalio_plus_t* board, bool wakeup, bool power_up,
                                      bool vcom) {
    uint16_t values = (uint16_t)((wakeup ? SQUID_METALIO_PLUS_EXPANDER_WAKEUP : 0) |
                                 (power_up ? SQUID_METALIO_PLUS_EXPANDER_PWRUP : 0) |
                                 (vcom ? SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL : 0));
    squid_err_t result = SQUID_ERR_IO;
    for (int attempt = 0; attempt < EXPANDER_WRITE_ATTEMPTS; attempt++) {
        result = set_expander_outputs(board, SQUID_METALIO_PLUS_EXPANDER_POWER_CHIP_LINES, values);
        if (result == SQUID_OK) return SQUID_OK;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGE(TAG, "power chip control lines not written");
    return result;
}

/* Our own expander setup: levels first, then directions, so no output glitches
 * while it turns from input into output. */
static squid_err_t take_over_expander(squid_metalio_plus_t* board) {
    board->expander_output_levels = EXPANDER_BOOT_LEVELS;
    squid_err_t result = write_expander_register(board, EXPANDER_REGISTER_OUTPUT, EXPANDER_BOOT_LEVELS);
    if (result == SQUID_OK) result = write_expander_register(board, EXPANDER_REGISTER_POLARITY, 0);
    if (result == SQUID_OK) {
        result = write_expander_register(board, EXPANDER_REGISTER_DIRECTION,
                                         (uint16_t)~EXPANDER_OUTPUTS);
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* Power                                                                      */
/* ------------------------------------------------------------------------- */

/* Output with the input left on, so the level can be read back. */
static void drive_low(int gpio_number) {
    gpio_hold_dis((gpio_num_t)gpio_number);
    gpio_reset_pin((gpio_num_t)gpio_number);
    gpio_set_direction((gpio_num_t)gpio_number, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_level((gpio_num_t)gpio_number, 0);
}

/* squid_board_ops_t.set_output_enable: XOE and MODE follow `enabled` together. */
static void set_output_enable(void* context, bool enabled) {
    (void)context;
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE, enabled ? 1 : 0);
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_MODE, enabled ? 1 : 0);
}

/* (Re)starts the limit timer to fire after `milliseconds`. */
static squid_err_t arm_power_timer(squid_metalio_plus_t* board, uint32_t milliseconds) {
    if (!board->power_limit_timer || board->destroying) return SQUID_ERR_STATE;
    esp_timer_stop(board->power_limit_timer); /* ESP_ERR_INVALID_STATE when not armed: fine */
    board->power_timer_due_us = esp_timer_get_time() + (int64_t)milliseconds * 1000;
    esp_err_t result = esp_timer_start_once(board->power_limit_timer, (uint64_t)milliseconds * 1000u);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/*
 * The power-down sequence. Caller holds power_lock.
 *
 * PWRUP low takes the rails and VCOM down (TPS65185 datasheet section
 * 8.4.4.4). If the expander cannot be written, the STANDBY bit of the power
 * chip's ENABLE register does the same over the chip's own I2C address
 * (section 8.3.1: "set the STANDBY bit ... or pull the PWRUP pin
 * low"). If neither gets through, the rails may still be up: `powered` stays
 * set (squid_metalio_plus_is_powered tells the truth), and the limit timer
 * tries again every POWER_OFF_RETRY_MS until one gets through.
 */
static squid_err_t power_off_locked(squid_metalio_plus_t* board) {
    set_output_enable(board, false);
    esp_rom_delay_us(OUTPUT_DISABLE_BEFORE_RAILS_US);
    squid_err_t result = set_power_chip_lines(board, true, false, false); /* VCOM and rails down */
    if (result != SQUID_OK) {
        result = squid_tps65185_write_register(&board->power_chip, SQUID_TPS65185_REGISTER_ENABLE,
                                             SQUID_TPS65185_ENABLE_STANDBY);
        if (result == SQUID_OK) ESP_LOGW(TAG, "rails taken down with the STANDBY bit instead");
    }
    if (result != SQUID_OK) {
        if (!board->power_off_failing) {
            ESP_LOGE(TAG, "power-off not written: the rails may still be up; retrying every %d ms",
                     POWER_OFF_RETRY_MS);
        }
        board->power_off_failing = true;
        board->powered = true;
        arm_power_timer(board, POWER_OFF_RETRY_MS);
        return result;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
    /* Asleep. If this write is lost the chip stays in standby: rails off. */
    set_power_chip_lines(board, false, false, false);
    if (board->power_limit_timer) esp_timer_stop(board->power_limit_timer);
    if (board->power_off_failing) ESP_LOGW(TAG, "power-off got through");
    board->power_off_failing = false;
    board->powered = false;
    return SQUID_OK;
}

/* squid_board_ops_t.power_off. */
static void power_off(void* context) {
    squid_metalio_plus_t* board = context;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    power_off_locked(board);
    xSemaphoreGive(board->power_lock);
}

/* Polls the power chip's PWR_GOOD line (via the expander) until it is high. */
static squid_err_t wait_power_good_pin(squid_metalio_plus_t* board, uint32_t timeout_ms) {
    TickType_t start = xTaskGetTickCount();
    do {
        uint16_t inputs = 0;
        if (read_expander_inputs(board, &inputs) == SQUID_OK &&
            (inputs & SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD)) {
            return SQUID_OK;
        }
        vTaskDelay(1);
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms));
    return SQUID_ERR_TIMING;
}

/* One attempt at the vendor power-up sequence. Caller holds power_lock. */
static squid_err_t power_on_once(squid_metalio_plus_t* board) {
    set_output_enable(board, false);
    gpio_set_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_BORDER, 0);

    /* WAKEUP with PWRUP low: standby, I2C answers, no rails yet. */
    squid_err_t result = set_power_chip_lines(board, true, false, false);
    if (result != SQUID_OK) return result;
    vTaskDelay(pdMS_TO_TICKS(WAKEUP_SETTLE_MS));

    uint8_t revision = 0;
    result = squid_tps65185_read_register(&board->power_chip, SQUID_TPS65185_REGISTER_REVISION, &revision);
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "power chip does not answer at 0x%02X", SQUID_TPS65185_I2C_ADDRESS);
        return result;
    }
    /* What the chip loaded from its nonvolatile memory, before we overwrite it. */
    squid_tps65185_read_vcom_millivolts(&board->power_chip, &board->power_up_vcom_millivolts);

    result = squid_tps65185_set_power_up_sequence(&board->power_chip, POWER_UP_RAIL_ORDER,
                                                POWER_UP_RAIL_DELAYS);
    if (result != SQUID_OK) return result;

    /* The rising edge of PWRUP starts the boost converters. */
    result = set_power_chip_lines(board, true, true, true);
    if (result != SQUID_OK) return result;
    if (wait_power_good_pin(board, POWER_GOOD_TIMEOUT_MS) != SQUID_OK) {
        ESP_LOGE(TAG, "PWR_GOOD did not rise (revision 0x%02X)", revision);
        return SQUID_ERR_TIMING;
    }

    result = squid_tps65185_write_register(&board->power_chip, SQUID_TPS65185_REGISTER_ENABLE,
                                         SQUID_TPS65185_ENABLE_ALL_RAILS);
    if (result == SQUID_OK) {
        result = squid_tps65185_set_vcom_millivolts(&board->power_chip, board->config.vcom_millivolts);
    }
    if (result != SQUID_OK) return result;
    if (squid_tps65185_wait_rails_good(&board->power_chip, POWER_GOOD_TIMEOUT_MS) != SQUID_OK) {
        ESP_LOGE(TAG, "rails not good");
        return SQUID_ERR_TIMING;
    }
    /* Every rail is good now. Read INT1/INT2 to clear what may have latched
     * while the rails ramped up, so check_power only sees faults from here on. */
    uint8_t ignored = 0;
    squid_tps65185_read_register(&board->power_chip, SQUID_TPS65185_REGISTER_INTERRUPT_1, &ignored);
    squid_tps65185_read_register(&board->power_chip, SQUID_TPS65185_REGISTER_INTERRUPT_2, &ignored);
    return SQUID_OK;
}

/* squid_board_ops_t.power_on: the power-up sequence, retried after a failure. */
static squid_err_t power_on(void* context) {
    squid_metalio_plus_t* board = context;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_ERR_IO;
    for (int attempt = 0; attempt <= POWER_ON_RETRIES; attempt++) {
        result = power_on_once(board);
        if (result == SQUID_OK) break;
        power_off_locked(board);
        vTaskDelay(pdMS_TO_TICKS(POWER_RETRY_PAUSE_MS));
    }
    if (result == SQUID_OK) {
        board->powered = true;
        /* No limit, no power: the rails never stay up unguarded. */
        result = arm_power_timer(board, board->config.power_on_limit_ms);
        if (result != SQUID_OK) {
            ESP_LOGE(TAG, "power-on limit timer not started: powering off");
            power_off_locked(board);
        }
    } else {
        ESP_LOGE(TAG, "panel power-on failed after %d attempts", POWER_ON_RETRIES + 1);
    }
    xSemaphoreGive(board->power_lock);
    return result;
}

/* Runs in the esp_timer task when the panel has been powered for too long,
 * or to retry a power-off that did not get through. */
static void power_limit_reached(void* context) {
    squid_metalio_plus_t* board = context;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    /* Early: the timer was re-armed while this callback waited for the lock. */
    bool due = esp_timer_get_time() >= board->power_timer_due_us;
    if (board->powered && !board->destroying && due) {
        ESP_LOGE(TAG, "panel still powered (limit %u ms): forcing power off",
                 (unsigned)board->config.power_on_limit_ms);
        power_off_locked(board);
    }
    xSemaphoreGive(board->power_lock);
}

/* Gives the semaphore in `context`: queued behind any limit callback already
 * due, so when it runs that callback has returned. */
static void signal_timer_task_flushed(void* context) {
    xSemaphoreGive((SemaphoreHandle_t)context);
}

/* Waits until no limit callback is running or about to run. The esp_timer
 * task runs callbacks one at a time, in order. */
static void flush_timer_task(void) {
    SemaphoreHandle_t flushed = xSemaphoreCreateBinary();
    esp_timer_handle_t flush_timer = NULL;
    esp_timer_create_args_t flush_args = {
        .callback = signal_timer_task_flushed,
        .arg = flushed,
        .name = "squid_flush",
    };
    if (flushed && esp_timer_create(&flush_args, &flush_timer) == ESP_OK &&
        esp_timer_start_once(flush_timer, 0) == ESP_OK) {
        xSemaphoreTake(flushed, portMAX_DELAY);
    } else {
        vTaskDelay(pdMS_TO_TICKS(POWER_OFF_RETRY_MS)); /* no memory: wait out one callback */
    }
    if (flush_timer) esp_timer_delete(flush_timer);
    if (flushed) vSemaphoreDelete(flushed);
}

/* ------------------------------------------------------------------------- */
/* Public                                                                     */
/* ------------------------------------------------------------------------- */

squid_err_t squid_metalio_plus_probe_power_chip(squid_metalio_plus_t* board, uint8_t* revision_out,
                                            int* celsius_out) {
    if (!board || !revision_out) return SQUID_ERR_ARG;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_ERR_ARG;
    if (board->powered) goto done; /* only from the off state */
    result = set_power_chip_lines(board, true, false, false);
    if (result != SQUID_OK) goto done;
    vTaskDelay(pdMS_TO_TICKS(WAKEUP_SETTLE_MS));
    result = squid_tps65185_read_register(&board->power_chip, SQUID_TPS65185_REGISTER_REVISION, revision_out);
    if (result == SQUID_OK && celsius_out) {
        if (squid_tps65185_read_temperature(&board->power_chip, celsius_out) != SQUID_OK) {
            *celsius_out = INT32_MIN; /* no reading */
        }
    }
    set_power_chip_lines(board, false, false, false);
done:
    xSemaphoreGive(board->power_lock);
    return result;
}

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
    }
    if (!board->config.power_on_limit_ms) {
        board->config.power_on_limit_ms = SQUID_METALIO_PLUS_DEFAULT_POWER_ON_LIMIT_MS;
    }

    /* Outputs disabled before anything else. */
    drive_low(SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE);
    drive_low(SQUID_METALIO_PLUS_GPIO_MODE);
    drive_low(SQUID_METALIO_PLUS_GPIO_BORDER);

    squid_err_t result = SQUID_ERR_NO_MEM;
    board->power_lock = xSemaphoreCreateMutex();
    if (!board->power_lock) goto failed;
    esp_timer_create_args_t timer_args = {
        .callback = power_limit_reached,
        .arg = board,
        .name = "squid_power_limit",
    };
    if (esp_timer_create(&timer_args, &board->power_limit_timer) != ESP_OK) goto failed;

    result = create_i2c_devices(board);
    if (result != SQUID_OK) goto failed;
    if (board->expander) {
        result = take_over_expander(board);
        if (result != SQUID_OK) {
            ESP_LOGE(TAG, "port expander not found at 0x%02X", SQUID_METALIO_PLUS_EXPANDER_ADDRESS);
            goto failed;
        }
    }
    /* The expander may still hold the power chip on from before a reset. */
    result = set_power_chip_lines(board, false, false, false);
    if (result != SQUID_OK) goto failed;

    *board_out = board;
    return SQUID_OK;

failed:
    squid_metalio_plus_destroy(board);
    return result;
}

void squid_metalio_plus_destroy(squid_metalio_plus_t* board) {
    if (!board) return;
    if (board->power_lock && (board->expander || board->config.expander_set_outputs)) {
        power_off(board);
    }
    if (board->power_limit_timer) {
        /* No callback may run (or re-arm the timer) once the board is freed. */
        xSemaphoreTake(board->power_lock, portMAX_DELAY);
        board->destroying = true;
        esp_timer_stop(board->power_limit_timer);
        xSemaphoreGive(board->power_lock);
        flush_timer_task();
        esp_timer_delete(board->power_limit_timer);
    }
    if (board->expander) i2c_master_bus_rm_device(board->expander);
    if (board->power_chip_device) i2c_master_bus_rm_device(board->power_chip_device);
    if (board->owns_i2c_bus) i2c_del_master_bus(board->config.i2c_bus);
    if (board->power_lock) vSemaphoreDelete(board->power_lock);
    heap_caps_free(board);
}

/* Reads the PWR_GOOD pin and the latched fault bits (which reading clears).
 * Any fault powers the panel off: the chip has either shut its rails down
 * already (and keeps them down until INT1/INT2 are read or WAKEUP toggles,
 * datasheet section 8.3.8) or is running a rail below its level. */
static squid_err_t check_power(void* context) {
    squid_metalio_plus_t* board = context;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_OK;
    if (!board->powered) {
        /* Never powered on, or switched off by the power-on time limit. */
        result = SQUID_ERR_POWER;
        goto done;
    }
    uint16_t inputs = 0;
    uint8_t interrupt_1 = 0;
    uint8_t interrupt_2 = 0;
    squid_err_t bus_result = read_expander_inputs(board, &inputs);
    if (bus_result == SQUID_OK) {
        bus_result = squid_tps65185_read_register(&board->power_chip,
                                                  SQUID_TPS65185_REGISTER_INTERRUPT_1, &interrupt_1);
    }
    if (bus_result == SQUID_OK) {
        bus_result = squid_tps65185_read_register(&board->power_chip,
                                                  SQUID_TPS65185_REGISTER_INTERRUPT_2, &interrupt_2);
    }
    if (interrupt_1 & SQUID_TPS65185_INTERRUPT_1_THERMAL_WARNING) {
        ESP_LOGW(TAG, "power chip close to thermal shutdown (INT1 0x%02X)", interrupt_1);
    }
    bool power_good_pin = (inputs & SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD) != 0;
    if (bus_result != SQUID_OK) {
        ESP_LOGE(TAG, "power status not readable: powering off");
        result = SQUID_ERR_POWER;
    } else if (!power_good_pin || (interrupt_1 & SQUID_TPS65185_INTERRUPT_1_FAULTS) ||
               (interrupt_2 & SQUID_TPS65185_INTERRUPT_2_FAULTS)) {
        ESP_LOGE(TAG, "power fault (PWR_GOOD pin %d, INT1 0x%02X, INT2 0x%02X): powering off",
                 power_good_pin, interrupt_1, interrupt_2);
        result = SQUID_ERR_POWER;
    }
    if (result != SQUID_OK) power_off_locked(board);
done:
    xSemaphoreGive(board->power_lock);
    return result;
}

squid_board_ops_t squid_metalio_plus_board_ops(squid_metalio_plus_t* board) {
    squid_board_ops_t ops = {
        .context = board,
        .power_on = power_on,
        .power_off = power_off,
        .set_output_enable = set_output_enable,
        .check_power = check_power,
    };
    return ops;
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

squid_err_t squid_metalio_plus_read_power_status(squid_metalio_plus_t* board,
                                             squid_metalio_plus_power_status_t* status_out) {
    if (!board || !status_out) return SQUID_ERR_ARG;
    memset(status_out, 0, sizeof(*status_out));
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    uint16_t inputs = 0;
    squid_err_t result = read_expander_inputs(board, &inputs);
    status_out->power_good_pin = (inputs & SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD) != 0;
    uint8_t vcom_low = 0;
    uint8_t vcom_high = 0;
    struct {
        uint8_t register_address;
        uint8_t* value;
    } reads[] = {
        {SQUID_TPS65185_REGISTER_ENABLE, &status_out->enable_register},
        {SQUID_TPS65185_REGISTER_VCOM_LOW, &vcom_low},
        {SQUID_TPS65185_REGISTER_VCOM_HIGH, &vcom_high},
        {SQUID_TPS65185_REGISTER_INTERRUPT_1, &status_out->interrupt_1},
        {SQUID_TPS65185_REGISTER_INTERRUPT_2, &status_out->interrupt_2},
        {SQUID_TPS65185_REGISTER_POWER_GOOD, &status_out->power_good_register},
    };
    for (size_t index = 0; index < sizeof(reads) / sizeof(reads[0]) && result == SQUID_OK; index++) {
        result = squid_tps65185_read_register(&board->power_chip, reads[index].register_address,
                                            reads[index].value);
    }
    status_out->vcom_millivolts = (((vcom_high & 0x01) << 8) | vcom_low) * 10;
    status_out->power_up_vcom_millivolts = board->power_up_vcom_millivolts;
    status_out->output_enable_level = gpio_get_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE);
    status_out->mode_level = gpio_get_level((gpio_num_t)SQUID_METALIO_PLUS_GPIO_MODE);
    xSemaphoreGive(board->power_lock);
    return result;
}

bool squid_metalio_plus_is_powered(const squid_metalio_plus_t* board) {
    return board && board->powered;
}

squid_err_t squid_metalio_plus_set_vcom_millivolts(squid_metalio_plus_t* board, int millivolts) {
    if (!board || millivolts <= 0 || millivolts > SQUID_TPS65185_VCOM_MAX_MILLIVOLTS) return SQUID_ERR_ARG;
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    board->config.vcom_millivolts = millivolts;
    squid_err_t result = SQUID_OK;
    if (board->powered) result = squid_tps65185_set_vcom_millivolts(&board->power_chip, millivolts);
    xSemaphoreGive(board->power_lock);
    return result;
}

squid_err_t squid_metalio_plus_measure_vcom(squid_metalio_plus_t* board, int averaging_code,
                                        int settle_frames, int frame_limit, squid_null_frame_scanner_t scan_null_frames,
                                        void* scanner_context,
                                        squid_metalio_plus_vcom_measurement_t* measurement_out) {
    if (!board || !scan_null_frames || !measurement_out || frame_limit <= 0 || settle_frames < 0) {
        return SQUID_ERR_ARG;
    }
    memset(measurement_out, 0, sizeof(*measurement_out));

    /* The lock is held only around each I2C step, not while frames scan, so
     * the power-on limit timer can still switch the panel off. */
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    squid_err_t result = board->powered ? squid_tps65185_float_vcom(&board->power_chip, averaging_code)
                                      : SQUID_ERR_STATE;
    xSemaphoreGive(board->power_lock);
    if (result == SQUID_OK && settle_frames > 0) result = scan_null_frames(scanner_context, settle_frames);
    if (result == SQUID_OK) {
        xSemaphoreTake(board->power_lock, portMAX_DELAY);
        result = board->powered
                     ? squid_tps65185_start_kickback_measurement(&board->power_chip, averaging_code)
                     : SQUID_ERR_STATE;
        xSemaphoreGive(board->power_lock);
    }
    if (result != SQUID_OK) {
        /* Drive VCOM again before giving up. */
        xSemaphoreTake(board->power_lock, portMAX_DELAY);
        if (board->powered) {
            squid_tps65185_finish_kickback_measurement(&board->power_chip, board->config.vcom_millivolts);
        }
        xSemaphoreGive(board->power_lock);
        return result;
    }
    int64_t start_us = esp_timer_get_time();

    bool done = false;
    while (result == SQUID_OK && !done) {
        if (measurement_out->frames_scanned >= frame_limit) {
            result = SQUID_ERR_TIMING;
            break;
        }
        result = scan_null_frames(scanner_context, VCOM_MEASUREMENT_FRAMES_PER_POLL);
        if (result != SQUID_OK) break;
        measurement_out->frames_scanned += VCOM_MEASUREMENT_FRAMES_PER_POLL;
        xSemaphoreTake(board->power_lock, portMAX_DELAY);
        result = board->powered
                     ? squid_tps65185_poll_kickback_measurement(&board->power_chip, &done,
                                                             &measurement_out->measured_millivolts)
                     : SQUID_ERR_STATE;
        xSemaphoreGive(board->power_lock);
    }
    measurement_out->duration_us = (uint32_t)(esp_timer_get_time() - start_us);

    /* Drive VCOM again whatever happened (if the panel is still powered). */
    xSemaphoreTake(board->power_lock, portMAX_DELAY);
    if (board->powered) {
        squid_err_t restore = squid_tps65185_finish_kickback_measurement(&board->power_chip,
                                                                     board->config.vcom_millivolts);
        if (result == SQUID_OK) result = restore;
    }
    xSemaphoreGive(board->power_lock);
    return result;
}

squid_err_t squid_metalio_plus_calibrate_vcom(squid_metalio_plus_t* board,
                                          const squid_metalio_plus_vcom_calibration_config_t* config,
                                          squid_null_frame_scanner_t scan_null_frames, void* scanner_context,
                                          squid_metalio_plus_vcom_calibration_t* calibration_out) {
    static const squid_metalio_plus_vcom_calibration_config_t defaults =
        SQUID_METALIO_PLUS_VCOM_CALIBRATION_DEFAULTS;
    if (!config) config = &defaults;
    if (!board || !scan_null_frames || !calibration_out || config->level_count < 2 ||
        config->level_count > SQUID_VCOM_MAX_DRIFT_POINTS || config->charge_frames < 0 ||
        config->float_frames <= 0 || config->frame_limit <= 0) {
        return SQUID_ERR_ARG;
    }
    memset(calibration_out, 0, sizeof(*calibration_out));
    if (!board->powered) return SQUID_ERR_STATE;

    const int configured_millivolts = board->config.vcom_millivolts;
    const int64_t start_us = esp_timer_get_time();
    squid_err_t result = SQUID_OK;
    for (int index = 0; index < config->level_count && result == SQUID_OK; index++) {
        squid_metalio_plus_vcom_measurement_t at_start;
        squid_metalio_plus_vcom_measurement_t after_float;
        result = squid_metalio_plus_set_vcom_millivolts(board, config->start_levels_millivolts[index]);
        if (result == SQUID_OK) result = scan_null_frames(scanner_context, config->charge_frames);
        if (result == SQUID_OK) {
            result = squid_metalio_plus_measure_vcom(board, config->averaging_code, 0, config->frame_limit,
                                                   scan_null_frames, scanner_context, &at_start);
        }
        if (result == SQUID_OK) {
            result = squid_metalio_plus_measure_vcom(board, config->averaging_code, config->float_frames,
                                                   config->frame_limit, scan_null_frames, scanner_context,
                                                   &after_float);
        }
        if (result == SQUID_OK) {
            squid_vcom_drift_point_t* point = &calibration_out->points[calibration_out->point_count++];
            point->start_millivolts = at_start.measured_millivolts;
            point->drift_millivolts = after_float.measured_millivolts - at_start.measured_millivolts;
            ESP_LOGI(TAG, "VCOM calibration: driven %d mV, read %d mV, after %d floating frames %+d mV",
                     config->start_levels_millivolts[index], point->start_millivolts, config->float_frames,
                     point->drift_millivolts);
        }
    }
    /* Back to the VCOM that was driven before, whatever happened. */
    squid_err_t restore = squid_metalio_plus_set_vcom_millivolts(board, configured_millivolts);
    calibration_out->duration_us = (uint32_t)(esp_timer_get_time() - start_us);
    if (result != SQUID_OK) return result;
    if (restore != SQUID_OK) return restore;

    result = squid_vcom_estimate_from_drifts(calibration_out->points, calibration_out->point_count,
                                           &calibration_out->estimate);
    if (result != SQUID_OK) return result;
    const squid_vcom_estimate_t* estimate = &calibration_out->estimate;
    ESP_LOGI(TAG, "VCOM calibration: estimate %d mV (slope %d per mille, worst residual %d mV, %lu ms)",
             estimate->estimate_millivolts, estimate->slope_permille, estimate->max_residual_millivolts,
             (unsigned long)(calibration_out->duration_us / 1000));
    if (estimate->estimate_millivolts < config->minimum_millivolts ||
        estimate->estimate_millivolts > config->maximum_millivolts ||
        estimate->max_residual_millivolts > config->maximum_residual_millivolts) {
        return SQUID_ERR_MEASUREMENT;
    }
    return SQUID_OK;
}
