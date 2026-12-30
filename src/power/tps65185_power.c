/*
 * SQUID: panel power from a TPS65185. See squid_tps65185_power.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_tps65185_power.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "../esp32/timer_task.h"

static const char* TAG = "squid_power";

/* Defaults for config fields left at 0. */
#define DEFAULT_WAKEUP_SETTLE_MS 50
#define DEFAULT_OUTPUT_DISABLE_US 12
#define DEFAULT_POWER_ON_LIMIT_MS 10000
#define DEFAULT_UP_SEQUENCE_ORDER 0xE4
#define DEFAULT_UP_SEQUENCE_DELAYS 0x55

#define POWER_GOOD_TIMEOUT_MS 200
#define POWER_ON_RETRIES 3 /* full power cycles after a failed first attempt */
#define POWER_RETRY_PAUSE_MS 100
#define CONTROL_LINE_WRITE_ATTEMPTS 3
/* A power-off that could not be written is tried again this often, from the
 * limit timer, until it gets through. */
#define POWER_OFF_RETRY_MS 100
/* From switching VCOM on to driving pixels. Chosen: the datasheet gives no
 * settling time. */
#define VCOM_SETTLE_MS 2

/* VCOM measurement: null frames scanned between checks for the result. */
#define VCOM_MEASUREMENT_FRAMES_PER_POLL 4

struct squid_tps65185_power {
    squid_tps65185_power_config_t config;
    SemaphoreHandle_t power_lock;       /* power_on / power_off / the limit timer */
    esp_timer_handle_t power_limit_timer; /* power-on limit, then power-off retries */
    bool powered;                       /* the rails are, or may still be, up */
    bool vcom_enabled;                  /* VCOM is driven (only while powered) */
    bool power_off_failing;             /* the last power-off did not get through */
    bool destroying;                    /* set by destroy: the timer is no longer re-armed */
    int64_t power_timer_due_us;         /* when the armed timer is due (a callback that
                                           waited on the lock past a re-arm sees it is early) */
    int power_up_vcom_millivolts;       /* VCOM the chip loaded at the last wake-up */
};

/*
 * Waits at least `milliseconds`. vTaskDelay(n) returns at the n-th tick from
 * now, up to a tick early, and pdMS_TO_TICKS rounds down: at 100 Hz, 1 or
 * 2 ms would be no wait at all. Waits shorter than a tick are spun instead.
 */
static void delay_at_least_ms(uint32_t milliseconds) {
    if (milliseconds < portTICK_PERIOD_MS) {
        esp_rom_delay_us(milliseconds * 1000u);
        return;
    }
    vTaskDelay((milliseconds + portTICK_PERIOD_MS - 1u) / portTICK_PERIOD_MS + 1u);
}

/* Sets the three control lines, retrying: a lost write while powering down
 * would leave VCOM on the glass. */
static squid_err_t set_control_lines(squid_tps65185_power_t* power, bool wakeup, bool power_up, bool vcom) {
    squid_err_t result = SQUID_ERR_IO;
    for (int attempt = 0; attempt < CONTROL_LINE_WRITE_ATTEMPTS; attempt++) {
        result = power->config.set_control_lines(power->config.context, wakeup, power_up, vcom);
        if (result == SQUID_OK) return SQUID_OK;
        delay_at_least_ms(2);
    }
    ESP_LOGE(TAG, "power chip control lines not written");
    return result;
}

/* (Re)starts the limit timer to fire after `milliseconds`. */
static squid_err_t arm_power_timer(squid_tps65185_power_t* power, uint32_t milliseconds) {
    if (!power->power_limit_timer || power->destroying) return SQUID_ERR_STATE;
    esp_timer_stop(power->power_limit_timer); /* ESP_ERR_INVALID_STATE when not armed: fine */
    power->power_timer_due_us = esp_timer_get_time() + (int64_t)milliseconds * 1000;
    esp_err_t result = esp_timer_start_once(power->power_limit_timer, (uint64_t)milliseconds * 1000u);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/*
 * The power-down sequence. Caller holds power_lock.
 *
 * PWRUP low takes the rails and VCOM down (TPS65185 datasheet section
 * 8.4.4.4). If the control lines cannot be written, the STANDBY bit of the power
 * chip's ENABLE register does the same over the chip's own I2C address
 * (section 8.3.1: "set the STANDBY bit ... or pull the PWRUP pin
 * low"). If neither gets through, the rails may still be up: `powered` stays
 * set (squid_tps65185_power_is_powered tells the truth), and the limit timer
 * tries again every POWER_OFF_RETRY_MS until one gets through.
 */
static squid_err_t power_off_locked(squid_tps65185_power_t* power) {
    /* Whatever this returns, the rails have to go. */
    (void)power->config.set_output_enable(power->config.context, false);
    esp_rom_delay_us(power->config.output_disable_us);
    squid_err_t result = set_control_lines(power, true, false, false); /* VCOM and rails down */
    if (result != SQUID_OK) {
        result = squid_tps65185_write_register(&power->config.chip, SQUID_TPS65185_REGISTER_ENABLE,
                                             SQUID_TPS65185_ENABLE_STANDBY);
        if (result == SQUID_OK) ESP_LOGW(TAG, "rails taken down with the STANDBY bit instead");
    }
    if (result != SQUID_OK) {
        if (!power->power_off_failing) {
            ESP_LOGE(TAG, "power-off not written: the rails may still be up; retrying every %d ms",
                     POWER_OFF_RETRY_MS);
        }
        power->power_off_failing = true;
        power->powered = true;
        arm_power_timer(power, POWER_OFF_RETRY_MS);
        return result;
    }
    delay_at_least_ms(1);
    /* Asleep. If this write is lost the chip stays in standby: rails off. */
    set_control_lines(power, false, false, false);
    if (power->power_limit_timer) esp_timer_stop(power->power_limit_timer);
    if (power->power_off_failing) ESP_LOGW(TAG, "power-off got through");
    power->power_off_failing = false;
    power->powered = false;
    power->vcom_enabled = false;
    return SQUID_OK;
}

/* squid_power_ops_t.power_off. */
static squid_err_t power_off(void* context) {
    squid_tps65185_power_t* power = context;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = power_off_locked(power);
    xSemaphoreGive(power->power_lock);
    return result;
}

/* Polls the chip's PWR_GOOD line until it is high. */
static squid_err_t wait_power_good_pin(squid_tps65185_power_t* power, uint32_t timeout_ms) {
    TickType_t start = xTaskGetTickCount();
    do {
        bool power_good = false;
        if (power->config.read_power_good(power->config.context, &power_good) == SQUID_OK && power_good) {
            return SQUID_OK;
        }
        vTaskDelay(1);
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms));
    return SQUID_ERR_TIMING;
}

/* One attempt at the power-up sequence. Caller holds power_lock. */
static squid_err_t power_on_once(squid_tps65185_power_t* power) {
    squid_err_t result = power->config.set_output_enable(power->config.context, false);
    if (result != SQUID_OK) return result; /* no rails on outputs that may be on */

    /* WAKEUP with PWRUP low: standby, I2C answers, no rails yet. */
    result = set_control_lines(power, true, false, false);
    if (result != SQUID_OK) return result;
    delay_at_least_ms(power->config.wakeup_settle_ms);

    uint8_t revision = 0;
    result = squid_tps65185_read_register(&power->config.chip, SQUID_TPS65185_REGISTER_REVISION, &revision);
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "power chip does not answer at 0x%02X", SQUID_TPS65185_I2C_ADDRESS);
        return result;
    }
    /* What the chip loaded from its nonvolatile memory, before we overwrite it. */
    squid_tps65185_read_vcom_millivolts(&power->config.chip, &power->power_up_vcom_millivolts);

    result = squid_tps65185_set_power_up_sequence(&power->config.chip, power->config.up_sequence_order,
                                                power->config.up_sequence_delays);
    if (result != SQUID_OK) return result;

    /* The rising edge of PWRUP starts the boost converters. */
    result = set_control_lines(power, true, true, true);
    if (result != SQUID_OK) return result;
    if (wait_power_good_pin(power, POWER_GOOD_TIMEOUT_MS) != SQUID_OK) {
        ESP_LOGE(TAG, "PWR_GOOD did not rise (revision 0x%02X)", revision);
        return SQUID_ERR_TIMING;
    }

    result = squid_tps65185_write_register(&power->config.chip, SQUID_TPS65185_REGISTER_ENABLE,
                                         SQUID_TPS65185_ENABLE_ALL_RAILS);
    if (result == SQUID_OK) {
        result = squid_tps65185_set_vcom_millivolts(&power->config.chip, power->config.vcom_millivolts);
    }
    if (result != SQUID_OK) return result;
    if (squid_tps65185_wait_rails_good(&power->config.chip, POWER_GOOD_TIMEOUT_MS) != SQUID_OK) {
        ESP_LOGE(TAG, "rails not good");
        return SQUID_ERR_TIMING;
    }
    /* Every rail is good now. Read INT1/INT2 to clear what may have latched
     * while the rails ramped up, so check_power only sees faults from here on. */
    uint8_t ignored = 0;
    squid_tps65185_read_register(&power->config.chip, SQUID_TPS65185_REGISTER_INTERRUPT_1, &ignored);
    squid_tps65185_read_register(&power->config.chip, SQUID_TPS65185_REGISTER_INTERRUPT_2, &ignored);
    return SQUID_OK;
}

/* squid_power_ops_t.power_on: the power-up sequence, retried after a failure. */
static squid_err_t power_on(void* context) {
    squid_tps65185_power_t* power = context;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_ERR_IO;
    for (int attempt = 0; attempt <= POWER_ON_RETRIES; attempt++) {
        result = power_on_once(power);
        if (result == SQUID_OK) break;
        power_off_locked(power);
        delay_at_least_ms(POWER_RETRY_PAUSE_MS);
    }
    if (result == SQUID_OK) {
        power->powered = true;
        power->power_off_failing = false;
        power->vcom_enabled = true;
        /* No limit, no power: the rails never stay up unguarded. */
        result = arm_power_timer(power, power->config.power_on_limit_ms);
        if (result != SQUID_OK) {
            ESP_LOGE(TAG, "power-on limit timer not started: powering off");
            power_off_locked(power);
        }
    } else {
        ESP_LOGE(TAG, "panel power-on failed after %d attempts", POWER_ON_RETRIES + 1);
    }
    xSemaphoreGive(power->power_lock);
    return result;
}

/* Runs in the esp_timer task when the panel has been powered for too long,
 * or to retry a power-off that did not get through. */
static void power_limit_reached(void* context) {
    squid_tps65185_power_t* power = context;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    /* Early: the timer was re-armed while this callback waited for the lock. */
    bool due = esp_timer_get_time() >= power->power_timer_due_us;
    if (power->powered && !power->destroying && due) {
        ESP_LOGE(TAG, "panel still powered (limit %u ms): forcing power off",
                 (unsigned)power->config.power_on_limit_ms);
        power_off_locked(power);
    }
    xSemaphoreGive(power->power_lock);
}

/* ------------------------------------------------------------------------- */
/* Public                                                                     */
/* ------------------------------------------------------------------------- */

squid_err_t squid_tps65185_power_create(const squid_tps65185_power_config_t* config,
                                    squid_tps65185_power_t** power_out) {
    if (!config || !power_out) return SQUID_ERR_ARG;
    *power_out = NULL;
    if (!config->chip.read_register || !config->chip.write_register || !config->set_control_lines ||
        !config->read_power_good || !config->set_output_enable || config->vcom_millivolts <= 0 ||
        config->vcom_millivolts > SQUID_TPS65185_VCOM_MAX_MILLIVOLTS) {
        return SQUID_ERR_ARG;
    }
    squid_tps65185_power_t* power = heap_caps_calloc(1, sizeof(*power), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!power) return SQUID_ERR_NO_MEM;
    power->config = *config;
    if (!power->config.power_on_limit_ms) power->config.power_on_limit_ms = DEFAULT_POWER_ON_LIMIT_MS;
    if (!power->config.wakeup_settle_ms) power->config.wakeup_settle_ms = DEFAULT_WAKEUP_SETTLE_MS;
    if (!power->config.output_disable_us) power->config.output_disable_us = DEFAULT_OUTPUT_DISABLE_US;
    if (!power->config.up_sequence_order) power->config.up_sequence_order = DEFAULT_UP_SEQUENCE_ORDER;
    if (!power->config.up_sequence_delays) power->config.up_sequence_delays = DEFAULT_UP_SEQUENCE_DELAYS;

    squid_err_t result = SQUID_ERR_NO_MEM;
    power->power_lock = xSemaphoreCreateMutex();
    if (!power->power_lock) goto failed;
    esp_timer_create_args_t timer_args = {
        .callback = power_limit_reached,
        .arg = power,
        .name = "squid_power_limit",
    };
    if (esp_timer_create(&timer_args, &power->power_limit_timer) != ESP_OK) goto failed;

    /* The control lines may still hold the chip on from before a reset. */
    (void)power->config.set_output_enable(power->config.context, false);
    result = set_control_lines(power, false, false, false);
    if (result != SQUID_OK) goto failed;
    *power_out = power;
    return SQUID_OK;

failed:
    squid_tps65185_power_destroy(power);
    return result;
}

void squid_tps65185_power_destroy(squid_tps65185_power_t* power) {
    if (!power) return;
    if (power->power_lock) power_off(power);
    if (power->power_limit_timer) {
        /* No callback may run (or re-arm the timer) once the memory is freed. */
        xSemaphoreTake(power->power_lock, portMAX_DELAY);
        power->destroying = true;
        esp_timer_stop(power->power_limit_timer);
        xSemaphoreGive(power->power_lock);
        squid_flush_timer_task();
        esp_timer_delete(power->power_limit_timer);
    }
    if (power->power_lock) vSemaphoreDelete(power->power_lock);
    heap_caps_free(power);
}

squid_err_t squid_tps65185_power_probe(squid_tps65185_power_t* power, uint8_t* revision_out,
                                            int* celsius_out) {
    if (!power || !revision_out) return SQUID_ERR_ARG;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_ERR_ARG;
    if (power->powered) goto done; /* only from the off state */
    result = set_control_lines(power, true, false, false);
    if (result != SQUID_OK) goto done;
    delay_at_least_ms(power->config.wakeup_settle_ms);
    result = squid_tps65185_read_register(&power->config.chip, SQUID_TPS65185_REGISTER_REVISION, revision_out);
    if (result == SQUID_OK && celsius_out) {
        if (squid_tps65185_read_temperature(&power->config.chip, celsius_out) != SQUID_OK) {
            *celsius_out = INT32_MIN; /* no reading */
        }
    }
    set_control_lines(power, false, false, false);
done:
    xSemaphoreGive(power->power_lock);
    return result;
}

/* Reads the PWR_GOOD pin and the latched fault bits (which reading clears).
 * Any fault powers the panel off: the chip has either shut its rails down
 * already (and keeps them down until INT1/INT2 are read or WAKEUP toggles,
 * datasheet section 8.3.8) or is running a rail below its level. */
static squid_err_t check_power(void* context) {
    squid_tps65185_power_t* power = context;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_OK;
    if (!power->powered) {
        /* Never powered on, or switched off by the power-on time limit. */
        result = SQUID_ERR_POWER;
        goto done;
    }
    bool power_good_pin = false;
    uint8_t interrupt_1 = 0;
    uint8_t interrupt_2 = 0;
    /* A VCOM fault bit means nothing while VCOM is switched off. */
    const uint8_t interrupt_2_faults = power->vcom_enabled
                                           ? SQUID_TPS65185_INTERRUPT_2_FAULTS
                                           : SQUID_TPS65185_INTERRUPT_2_FAULTS & ~SQUID_TPS65185_INTERRUPT_2_VCOM_FAULT;
    squid_err_t bus_result = power->config.read_power_good(power->config.context, &power_good_pin);
    if (bus_result == SQUID_OK) {
        bus_result = squid_tps65185_read_register(&power->config.chip,
                                                  SQUID_TPS65185_REGISTER_INTERRUPT_1, &interrupt_1);
    }
    if (bus_result == SQUID_OK) {
        bus_result = squid_tps65185_read_register(&power->config.chip,
                                                  SQUID_TPS65185_REGISTER_INTERRUPT_2, &interrupt_2);
    }
    if (interrupt_1 & SQUID_TPS65185_INTERRUPT_1_THERMAL_WARNING) {
        ESP_LOGW(TAG, "power chip close to thermal shutdown (INT1 0x%02X)", interrupt_1);
    }
    if (bus_result != SQUID_OK) {
        ESP_LOGE(TAG, "power status not readable: powering off");
        result = SQUID_ERR_POWER;
    } else if (!power_good_pin || (interrupt_1 & SQUID_TPS65185_INTERRUPT_1_FAULTS) ||
               (interrupt_2 & interrupt_2_faults)) {
        ESP_LOGE(TAG, "power fault (PWR_GOOD pin %d, INT1 0x%02X, INT2 0x%02X): powering off",
                 power_good_pin, interrupt_1, interrupt_2);
        result = SQUID_ERR_POWER;
    }
    if (result != SQUID_OK) power_off_locked(power);
done:
    xSemaphoreGive(power->power_lock);
    return result;
}

/* squid_power_ops_t.set_output_enable. */
static squid_err_t set_output_enable(void* context, bool enabled) {
    squid_tps65185_power_t* power = context;
    return power->config.set_output_enable(power->config.context, enabled);
}

/* squid_power_ops_t.set_vcom_enabled. */
static squid_err_t set_vcom_enabled(void* context, bool enabled) {
    return squid_tps65185_power_set_vcom_enabled(context, enabled);
}

/* squid_power_ops_t.set_vcom_millivolts. */
static squid_err_t set_vcom_millivolts(void* context, int millivolts) {
    return squid_tps65185_power_set_vcom_millivolts(context, millivolts);
}

/* squid_power_ops_t.measure_vcom. */
static squid_err_t measure_vcom(void* context, squid_null_frame_scanner_t scan_null_frames,
                                void* scanner_context, int* millivolts_out) {
    squid_tps65185_power_t* power = context;
    squid_tps65185_vcom_calibration_t calibration = {0};
    squid_err_t result = squid_tps65185_power_calibrate_vcom(power, power->config.vcom_calibration,
                                                             scan_null_frames, scanner_context, &calibration);
    ESP_LOGI(TAG, "VCOM calibration: result %d, %d points, estimate %d mV, worst residual %d mV, %lu ms",
             (int)result, calibration.point_count, calibration.estimate.estimate_millivolts,
             calibration.estimate.max_residual_millivolts, (unsigned long)(calibration.duration_us / 1000));
    if (result == SQUID_OK) *millivolts_out = calibration.estimate.estimate_millivolts;
    return result;
}

squid_power_ops_t squid_tps65185_power_ops(squid_tps65185_power_t* power) {
    squid_power_ops_t ops = {
        .context = power,
        .power_on = power_on,
        .power_off = power_off,
        .set_output_enable = set_output_enable,
        .check_power = check_power,
        .set_vcom_enabled = set_vcom_enabled,
        .set_vcom_millivolts = set_vcom_millivolts,
        .measure_vcom = measure_vcom,
    };
    return ops;
}

/* squid_power_ops_t.destroy. */
static void destroy(void* context) { squid_tps65185_power_destroy(context); }

squid_err_t squid_tps65185_create_ops(const squid_tps65185_power_config_t* config,
                                      const squid_power_options_t* options, squid_power_ops_t* ops_out) {
    if (!config || !options || !ops_out) return SQUID_ERR_ARG;
    squid_tps65185_power_config_t merged = *config;
    if (options->vcom_millivolts) merged.vcom_millivolts = options->vcom_millivolts;
    if (merged.power_on_limit_ms < options->power_on_limit_ms) merged.power_on_limit_ms = options->power_on_limit_ms;
    squid_tps65185_power_t* power;
    squid_err_t result = squid_tps65185_power_create(&merged, &power);
    if (result != SQUID_OK) return result;
    *ops_out = squid_tps65185_power_ops(power);
    ops_out->destroy = destroy;
    return SQUID_OK;
}

squid_err_t squid_tps65185_power_read_status(squid_tps65185_power_t* power,
                                             squid_tps65185_power_status_t* status_out) {
    if (!power || !status_out) return SQUID_ERR_ARG;
    memset(status_out, 0, sizeof(*status_out));
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = power->config.read_power_good(power->config.context, &status_out->power_good_pin);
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
        result = squid_tps65185_read_register(&power->config.chip, reads[index].register_address,
                                            reads[index].value);
    }
    status_out->vcom_millivolts = (((vcom_high & 0x01) << 8) | vcom_low) * 10;
    status_out->power_up_vcom_millivolts = power->power_up_vcom_millivolts;
    xSemaphoreGive(power->power_lock);
    return result;
}

/* VCOM on with the rails up: VCOM_CTRL and ENABLE's VCOM_EN together, since the
 * datasheet does not say which of the two is enough. Caller holds power_lock. */
static squid_err_t vcom_on_locked(squid_tps65185_power_t* power) {
    /* The rails may have dropped since the last update. */
    bool power_good = false;
    squid_err_t result = power->config.read_power_good(power->config.context, &power_good);
    if (result != SQUID_OK) return result;
    if (!power_good) return SQUID_ERR_POWER;
    result = squid_tps65185_write_register(&power->config.chip, SQUID_TPS65185_REGISTER_ENABLE,
                                           SQUID_TPS65185_ENABLE_ALL_RAILS);
    if (result == SQUID_OK) result = set_control_lines(power, true, true, true);
    if (result != SQUID_OK) return result;
    delay_at_least_ms(VCOM_SETTLE_MS);
    /* A real VCOM fault takes the rails down, which PWR_GOOD shows. With the
     * rails still up, VCOMF only recorded the switching: reading INT2 clears
     * it. The other faults always count. */
    result = power->config.read_power_good(power->config.context, &power_good);
    if (result != SQUID_OK) return result;
    if (!power_good) return SQUID_ERR_POWER;
    uint8_t interrupt_2 = 0;
    result = squid_tps65185_read_register(&power->config.chip, SQUID_TPS65185_REGISTER_INTERRUPT_2, &interrupt_2);
    if (result != SQUID_OK) return result;
    if (interrupt_2 & SQUID_TPS65185_INTERRUPT_2_FAULTS & ~SQUID_TPS65185_INTERRUPT_2_VCOM_FAULT) {
        ESP_LOGE(TAG, "power fault while VCOM was off (INT2 0x%02X)", interrupt_2);
        return SQUID_ERR_POWER;
    }
    return SQUID_OK;
}

/* VCOM off, rails kept up. Caller holds power_lock. */
static squid_err_t vcom_off_locked(squid_tps65185_power_t* power) {
    squid_err_t result = power->config.set_output_enable(power->config.context, false);
    if (result != SQUID_OK) return result; /* the caller powers off */
    esp_rom_delay_us(power->config.output_disable_us);
    result = set_control_lines(power, true, true, false);
    if (result != SQUID_OK) return result;
    return squid_tps65185_write_register(&power->config.chip, SQUID_TPS65185_REGISTER_ENABLE,
                                         SQUID_TPS65185_ENABLE_ALL_RAILS & ~SQUID_TPS65185_ENABLE_VCOM);
}

squid_err_t squid_tps65185_power_set_vcom_enabled(squid_tps65185_power_t* power, bool enabled) {
    if (!power) return SQUID_ERR_ARG;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_OK;
    if (!power->powered || power->power_off_failing) {
        result = SQUID_ERR_STATE;
        goto done;
    }
    if (enabled != power->vcom_enabled) {
        result = enabled ? vcom_on_locked(power) : vcom_off_locked(power);
        if (result == SQUID_OK) power->vcom_enabled = enabled;
    }
    if (result == SQUID_OK) result = arm_power_timer(power, power->config.power_on_limit_ms);
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "VCOM not switched %s: powering off", enabled ? "on" : "off");
        power_off_locked(power);
    }
done:
    xSemaphoreGive(power->power_lock);
    return result;
}

bool squid_tps65185_power_is_powered(const squid_tps65185_power_t* power) {
    return power && power->powered;
}

squid_err_t squid_tps65185_power_set_vcom_millivolts(squid_tps65185_power_t* power, int millivolts) {
    if (!power || millivolts <= 0 || millivolts > SQUID_TPS65185_VCOM_MAX_MILLIVOLTS) return SQUID_ERR_ARG;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = SQUID_OK;
    if (power->powered) result = squid_tps65185_set_vcom_millivolts(&power->config.chip, millivolts);
    if (result == SQUID_OK) power->config.vcom_millivolts = millivolts;
    xSemaphoreGive(power->power_lock);
    return result;
}

squid_err_t squid_tps65185_power_measure_vcom(squid_tps65185_power_t* power, int averaging_code,
                                        int settle_frames, int frame_limit, squid_null_frame_scanner_t scan_null_frames,
                                        void* scanner_context,
                                        squid_tps65185_vcom_measurement_t* measurement_out) {
    if (!power || !scan_null_frames || !measurement_out || frame_limit <= 0 || settle_frames < 0) {
        return SQUID_ERR_ARG;
    }
    memset(measurement_out, 0, sizeof(*measurement_out));

    /* The lock is held only around each I2C step, not while frames scan, so
     * the power-on limit timer can still switch the panel off. */
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    squid_err_t result = power->powered && power->vcom_enabled
                             ? squid_tps65185_float_vcom(&power->config.chip, averaging_code)
                             : SQUID_ERR_STATE;
    xSemaphoreGive(power->power_lock);
    if (result == SQUID_OK && settle_frames > 0) result = scan_null_frames(scanner_context, settle_frames);
    if (result == SQUID_OK) {
        xSemaphoreTake(power->power_lock, portMAX_DELAY);
        result = power->powered
                     ? squid_tps65185_start_kickback_measurement(&power->config.chip, averaging_code)
                     : SQUID_ERR_STATE;
        xSemaphoreGive(power->power_lock);
    }
    if (result != SQUID_OK) {
        /* Drive VCOM again before giving up. */
        xSemaphoreTake(power->power_lock, portMAX_DELAY);
        if (power->powered) {
            squid_tps65185_finish_kickback_measurement(&power->config.chip, power->config.vcom_millivolts);
        }
        xSemaphoreGive(power->power_lock);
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
        xSemaphoreTake(power->power_lock, portMAX_DELAY);
        result = power->powered
                     ? squid_tps65185_poll_kickback_measurement(&power->config.chip, &done,
                                                             &measurement_out->measured_millivolts)
                     : SQUID_ERR_STATE;
        xSemaphoreGive(power->power_lock);
    }
    measurement_out->duration_us = (uint32_t)(esp_timer_get_time() - start_us);

    /* Drive VCOM again whatever happened (if the panel is still powered). */
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    if (power->powered) {
        squid_err_t restore = squid_tps65185_finish_kickback_measurement(&power->config.chip,
                                                                     power->config.vcom_millivolts);
        if (result == SQUID_OK) result = restore;
    }
    xSemaphoreGive(power->power_lock);
    return result;
}

squid_err_t squid_tps65185_power_calibrate_vcom(squid_tps65185_power_t* power,
                                          const squid_tps65185_vcom_calibration_config_t* config,
                                          squid_null_frame_scanner_t scan_null_frames, void* scanner_context,
                                          squid_tps65185_vcom_calibration_t* calibration_out) {
    static const squid_tps65185_vcom_calibration_config_t defaults =
        SQUID_TPS65185_VCOM_CALIBRATION_DEFAULTS;
    if (!config) config = &defaults;
    if (!power || !scan_null_frames || !calibration_out || config->level_count < 2 ||
        config->level_count > SQUID_VCOM_MAX_DRIFT_POINTS || config->charge_frames < 0 ||
        config->float_frames <= 0 || config->frame_limit <= 0) {
        return SQUID_ERR_ARG;
    }
    memset(calibration_out, 0, sizeof(*calibration_out));
    if (!power->powered || !power->vcom_enabled) return SQUID_ERR_STATE;

    const int configured_millivolts = power->config.vcom_millivolts;
    const int64_t start_us = esp_timer_get_time();
    squid_err_t result = SQUID_OK;
    for (int index = 0; index < config->level_count && result == SQUID_OK; index++) {
        squid_tps65185_vcom_measurement_t at_start;
        squid_tps65185_vcom_measurement_t after_float;
        result = squid_tps65185_power_set_vcom_millivolts(power, config->start_levels_millivolts[index]);
        if (result == SQUID_OK && config->charge_frames > 0) {
            result = scan_null_frames(scanner_context, config->charge_frames);
        }
        if (result == SQUID_OK) {
            result = squid_tps65185_power_measure_vcom(power, config->averaging_code, 0, config->frame_limit,
                                                   scan_null_frames, scanner_context, &at_start);
        }
        if (result == SQUID_OK) {
            result = squid_tps65185_power_measure_vcom(power, config->averaging_code, config->float_frames,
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
    /* Back to the VCOM that was driven before, whatever happened. If the chip
     * cannot be written now, the next power-up writes it. */
    squid_err_t restore = SQUID_OK;
    xSemaphoreTake(power->power_lock, portMAX_DELAY);
    power->config.vcom_millivolts = configured_millivolts;
    if (power->powered) restore = squid_tps65185_set_vcom_millivolts(&power->config.chip, configured_millivolts);
    xSemaphoreGive(power->power_lock);
    calibration_out->duration_us = (uint32_t)(esp_timer_get_time() - start_us);
    if (result != SQUID_OK) return result;
    if (restore != SQUID_OK) return restore;

    result = squid_vcom_estimate_from_drifts(calibration_out->points, calibration_out->point_count,
                                           &calibration_out->estimate);
    if (result != SQUID_OK) return result;
    const squid_vcom_estimate_t* estimate = &calibration_out->estimate;
    ESP_LOGI(TAG, "VCOM calibration: estimate %d mV (slope %d per mille, worst residual %d mV = %d mV of estimate, %lu ms)",
             estimate->estimate_millivolts, estimate->slope_permille, estimate->max_residual_millivolts,
             estimate->crossing_error_millivolts,
             (unsigned long)(calibration_out->duration_us / 1000));
    if (estimate->estimate_millivolts < config->minimum_millivolts ||
        estimate->estimate_millivolts > config->maximum_millivolts ||
        estimate->crossing_error_millivolts > config->maximum_crossing_error_millivolts) {
        return SQUID_ERR_MEASUREMENT;
    }
    return SQUID_OK;
}
