/*
 * SQUID: TPS65185 register access. See squid_tps65185.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_tps65185.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* A thermistor conversion takes a few milliseconds. */
#define TEMPERATURE_CONVERSION_TIMEOUT_MS 50
/* From the start command to the first look at it. */
#define TEMPERATURE_CONVERSION_START_MS 2

squid_err_t squid_tps65185_read_register(const squid_tps65185_t* chip, uint8_t register_address,
                                     uint8_t* value_out) {
    if (!chip || !chip->read_register || !value_out) return SQUID_ERR_ARG;
    return chip->read_register(chip->context, register_address, value_out);
}

squid_err_t squid_tps65185_write_register(const squid_tps65185_t* chip, uint8_t register_address,
                                      uint8_t value) {
    if (!chip || !chip->write_register) return SQUID_ERR_ARG;
    return chip->write_register(chip->context, register_address, value);
}

squid_err_t squid_tps65185_set_power_up_sequence(const squid_tps65185_t* chip, uint8_t order,
                                             uint8_t delays) {
    squid_err_t result = squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_UP_SEQUENCE_0, order);
    if (result != SQUID_OK) return result;
    return squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_UP_SEQUENCE_1, delays);
}

squid_err_t squid_tps65185_set_vcom_millivolts(const squid_tps65185_t* chip, int millivolts) {
    if (millivolts < 0 || millivolts > SQUID_TPS65185_VCOM_MAX_MILLIVOLTS) return SQUID_ERR_ARG;
    unsigned vcom_code = (unsigned)millivolts / 10u;
    /* Two writes for a 9-bit value, high bit first. Below 2.56 V the high bit
     * is 0 either way, so VCOM steps straight from the old value to the new. */
    squid_err_t result = squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_VCOM_HIGH,
                                                   (uint8_t)((vcom_code >> 8) & 0x01u));
    if (result != SQUID_OK) return result;
    return squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_VCOM_LOW,
                                       (uint8_t)(vcom_code & 0xFFu));
}

squid_err_t squid_tps65185_read_vcom_millivolts(const squid_tps65185_t* chip, int* millivolts_out) {
    if (!millivolts_out) return SQUID_ERR_ARG;
    uint8_t vcom_low = 0;
    uint8_t vcom_high = 0;
    squid_err_t result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_VCOM_LOW, &vcom_low);
    if (result == SQUID_OK) {
        result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_VCOM_HIGH, &vcom_high);
    }
    if (result != SQUID_OK) return result;
    *millivolts_out = (int)((((unsigned)vcom_high & 0x01u) << 8) | vcom_low) * 10;
    return SQUID_OK;
}

/* VCOM2 bits for a floating VCOM pin with the given averaging. */
static uint8_t kickback_settings(int averaging_code) {
    return (uint8_t)(SQUID_TPS65185_VCOM2_HIGH_IMPEDANCE |
                     (averaging_code << SQUID_TPS65185_VCOM2_AVERAGE_SHIFT));
}

squid_err_t squid_tps65185_float_vcom(const squid_tps65185_t* chip, int averaging_code) {
    if (averaging_code < 0 || averaging_code > 3) return SQUID_ERR_ARG;
    return squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_VCOM_HIGH,
                                       kickback_settings(averaging_code));
}

squid_err_t squid_tps65185_start_kickback_measurement(const squid_tps65185_t* chip,
                                                  int averaging_code) {
    if (averaging_code < 0 || averaging_code > 3) return SQUID_ERR_ARG;
    uint8_t settings = kickback_settings(averaging_code);
    /* HiZ again, in case the caller did not float the pin first. */
    squid_err_t result = squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_VCOM_HIGH, settings);
    if (result != SQUID_OK) return result;
    /* Reading INT1 clears an ACQC left over from an earlier measurement. */
    uint8_t stale_events = 0;
    result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_INTERRUPT_1, &stale_events);
    if (result != SQUID_OK) return result;
    return squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_VCOM_HIGH,
                                       settings | SQUID_TPS65185_VCOM2_ACQUIRE);
}

squid_err_t squid_tps65185_poll_kickback_measurement(const squid_tps65185_t* chip, bool* done_out,
                                                 int* millivolts_out) {
    if (!done_out || !millivolts_out) return SQUID_ERR_ARG;
    *done_out = false;
    uint8_t events = 0;
    squid_err_t result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_INTERRUPT_1, &events);
    if (result != SQUID_OK || !(events & SQUID_TPS65185_INTERRUPT_1_ACQUISITION_DONE)) return result;
    result = squid_tps65185_read_vcom_millivolts(chip, millivolts_out);
    if (result == SQUID_OK) *done_out = true;
    return result;
}

squid_err_t squid_tps65185_finish_kickback_measurement(const squid_tps65185_t* chip,
                                                   int vcom_millivolts) {
    /* set_vcom_millivolts writes VCOM2 with only VCOM[8], which clears HiZ
     * (the amplifier drives the pin again), ACQ and AVG. */
    return squid_tps65185_set_vcom_millivolts(chip, vcom_millivolts);
}

squid_err_t squid_tps65185_wait_rails_good(const squid_tps65185_t* chip, uint32_t timeout_ms) {
    TickType_t start = xTaskGetTickCount();
    do {
        uint8_t power_good = 0;
        if (squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_POWER_GOOD, &power_good) == SQUID_OK &&
            (power_good & SQUID_TPS65185_POWER_GOOD_ALL_RAILS) == SQUID_TPS65185_POWER_GOOD_ALL_RAILS) {
            return SQUID_OK;
        }
        vTaskDelay(1);
    } while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms));
    return SQUID_ERR_TIMING;
}

squid_err_t squid_tps65185_read_temperature(const squid_tps65185_t* chip, int* celsius_out) {
    if (!celsius_out) return SQUID_ERR_ARG;
    squid_err_t result = squid_tps65185_write_register(chip, SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL,
                                                   SQUID_TPS65185_TEMPERATURE_START);
    if (result != SQUID_OK) return result;
    /* Not at once: for a moment the register still reads as after the last
     * conversion, and the reading would be that one's, 0 C after a cold start.
     * Whole ticks and one more, because the first may be almost over. */
    vTaskDelay((TEMPERATURE_CONVERSION_START_MS + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS + 1);
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint8_t control = 0;
        result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL, &control);
        if (result != SQUID_OK) return result;
        /* CONV_END also reads 1 before the conversion starts; READ_THERM clears
         * itself only when it is over (datasheet SLVSAQ8G, TMST1 register). */
        if (!(control & SQUID_TPS65185_TEMPERATURE_START) &&
            (control & SQUID_TPS65185_TEMPERATURE_CONVERSION_DONE)) {
            break;
        }
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(TEMPERATURE_CONVERSION_TIMEOUT_MS)) {
            return SQUID_ERR_TIMING;
        }
        vTaskDelay(1);
    }
    uint8_t raw = 0;
    result = squid_tps65185_read_register(chip, SQUID_TPS65185_REGISTER_TEMPERATURE, &raw);
    if (result != SQUID_OK) return result;
    *celsius_out = (int8_t)raw; /* two's complement */
    return SQUID_OK;
}
