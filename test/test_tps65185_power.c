/*
 * SQUID tests: panel power from a TPS65185 (src/power/tps65185_power.c), against
 * a simulated chip, simulated control lines and simulated time; and the
 * tested board's port expander, which carries those lines.
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <string.h>

#include "esp_rom_sys.h"
#include "driver/i2c_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "squid_board_metalio_plus.h"
#include "squid/squid_tps65185_power.h"
#include "test_framework.h"

#include "esp_stubs/simulated_time.h"

/* ---- simulated chip and wiring ---- */

#define PANEL_VCOM_MILLIVOLTS 2050.0
#define DRIFT_PER_150_FRAMES 0.2 /* of the distance to the panel's VCOM */

typedef struct {
    uint8_t registers[32];
    bool wakeup, power_up, vcom_control, outputs_enabled;
    bool rails_up;
    bool vcom_floating;
    double backplane_millivolts;
    bool lines_fail, registers_fail, power_good_fails, output_disable_fails;
    int acquisitions;           /* kick-back readings taken */
    int misread_acquisition;    /* this one (1-based; 0: none) reads wrong ... */
    double misread_millivolts;  /* ... by this much */
    int power_ups;              /* rising edges of PWRUP */
    int temperature_celsius;    /* what the next conversion finds */
    int conversion_polls_left;  /* TMST1 reads until the running conversion is done */
    bool conversion_done_early; /* CONV_END still reads 1 while a conversion runs */
    int64_t conversion_shows_us; /* until then TMST1 reads as after the last conversion */
    int slept_while_powering;   /* WAKEUP fell with PWRUP or VCOM_CTRL still high */
    int rails_dropped_enabled;  /* rails dropped while the outputs were on */
    int64_t outputs_disabled_us;
    int64_t shortest_disable_to_drop_us;
} fake_board_t;

static fake_board_t fake;

static void drop_rails(void) {
    if (!fake.rails_up) return;
    if (fake.outputs_enabled) fake.rails_dropped_enabled++;
    int64_t since_disabled_us = stub_time_us - fake.outputs_disabled_us;
    if (since_disabled_us < fake.shortest_disable_to_drop_us) fake.shortest_disable_to_drop_us = since_disabled_us;
    fake.rails_up = false;
}

static int vcom_register_millivolts(void) {
    return (((fake.registers[SQUID_TPS65185_REGISTER_VCOM_HIGH] & 1) << 8) |
            fake.registers[SQUID_TPS65185_REGISTER_VCOM_LOW]) * 10;
}

static squid_err_t fake_read_register(void* context, uint8_t address, uint8_t* value_out) {
    (void)context;
    if (fake.registers_fail || !fake.wakeup) return SQUID_ERR_IO;
    *value_out = fake.registers[address];
    if (address == SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL && stub_time_us < fake.conversion_shows_us) {
        *value_out = SQUID_TPS65185_TEMPERATURE_CONVERSION_DONE;
    } else if (address == SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL && fake.conversion_polls_left > 0) {
        *value_out = SQUID_TPS65185_TEMPERATURE_START |
                     (fake.conversion_done_early ? SQUID_TPS65185_TEMPERATURE_CONVERSION_DONE : 0);
        if (--fake.conversion_polls_left == 0) {
            fake.registers[SQUID_TPS65185_REGISTER_TEMPERATURE] = (uint8_t)fake.temperature_celsius;
            fake.registers[address] = SQUID_TPS65185_TEMPERATURE_CONVERSION_DONE;
        }
    }
    if (address == SQUID_TPS65185_REGISTER_POWER_GOOD) *value_out = fake.rails_up ? 0xFA : 0;
    if (address == SQUID_TPS65185_REGISTER_INTERRUPT_1 || address == SQUID_TPS65185_REGISTER_INTERRUPT_2) {
        fake.registers[address] = 0; /* cleared by reading */
    }
    return SQUID_OK;
}

static squid_err_t fake_write_register(void* context, uint8_t address, uint8_t value) {
    (void)context;
    if (fake.registers_fail || !fake.wakeup) return SQUID_ERR_IO;
    fake.registers[address] = value;
    if (address == SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL && (value & SQUID_TPS65185_TEMPERATURE_START)) {
        fake.conversion_polls_left = 2;
        fake.conversion_shows_us = stub_time_us + 1000;
    }
    if (address == SQUID_TPS65185_REGISTER_ENABLE && (value & SQUID_TPS65185_ENABLE_STANDBY)) drop_rails();
    if (address == SQUID_TPS65185_REGISTER_VCOM_HIGH) {
        fake.vcom_floating = (value & SQUID_TPS65185_VCOM2_HIGH_IMPEDANCE) != 0;
        if (value & SQUID_TPS65185_VCOM2_ACQUIRE) {
            double reading = fake.backplane_millivolts;
            if (++fake.acquisitions == fake.misread_acquisition) reading += fake.misread_millivolts;
            unsigned code = (unsigned)lround(reading / 10.0);
            fake.registers[SQUID_TPS65185_REGISTER_VCOM_LOW] = (uint8_t)code;
            fake.registers[SQUID_TPS65185_REGISTER_VCOM_HIGH] =
                (uint8_t)((value & ~SQUID_TPS65185_VCOM2_ACQUIRE) | (code >> 8));
            fake.registers[SQUID_TPS65185_REGISTER_INTERRUPT_1] |= SQUID_TPS65185_INTERRUPT_1_ACQUISITION_DONE;
        }
    }
    return SQUID_OK;
}

static squid_err_t fake_set_control_lines(void* context, bool wakeup, bool power_up, bool vcom) {
    (void)context;
    if (fake.lines_fail) return SQUID_ERR_IO;
    if (power_up && !fake.power_up) {
        CHECK(fake.wakeup); /* never straight from sleep */
        fake.power_ups++;
        fake.rails_up = true;
    }
    if (!power_up) drop_rails();
    if (fake.wakeup && !wakeup && (fake.power_up || fake.vcom_control)) fake.slept_while_powering++;
    fake.wakeup = wakeup;
    fake.power_up = power_up;
    fake.vcom_control = vcom;
    return SQUID_OK;
}

static squid_err_t fake_read_power_good(void* context, bool* power_good_out) {
    (void)context;
    *power_good_out = fake.rails_up && !fake.power_good_fails;
    return SQUID_OK;
}

static squid_err_t fake_set_output_enable(void* context, bool enabled) {
    (void)context;
    if (!enabled && fake.output_disable_fails) return SQUID_ERR_IO;
    if (fake.outputs_enabled && !enabled) fake.outputs_disabled_us = stub_time_us;
    fake.outputs_enabled = enabled;
    return SQUID_OK;
}

/* Null frames at 85 Hz: a driven backplane follows VCOM, a floating one drifts. */
static squid_err_t fake_scan_null_frames(void* context, int frame_count) {
    (void)context;
    double step = 1.0 - pow(1.0 - DRIFT_PER_150_FRAMES, 1.0 / 150.0);
    for (int frame = 0; frame < frame_count; frame++) {
        if (fake.vcom_floating) {
            fake.backplane_millivolts += (PANEL_VCOM_MILLIVOLTS - fake.backplane_millivolts) * step;
        } else {
            fake.backplane_millivolts = vcom_register_millivolts();
        }
        advance_time_us(11764);
    }
    return SQUID_OK;
}

/* ---- simulated port expander (TCA9555), for the board's own I2C path ---- */

static struct {
    uint16_t outputs;
    int output_writes;
    int lose_replies_after; /* after this many more output writes ... */
    int lose_replies;       /* ... this many take effect but report failure */
} fake_expander;

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t* bytes, size_t byte_count,
                              int timeout_ms) {
    (void)timeout_ms;
    if ((uintptr_t)device == SQUID_TPS65185_I2C_ADDRESS) {
        CHECK_EQUAL_INT(2, (int)byte_count);
        return fake_write_register(NULL, bytes[0], bytes[1]) == SQUID_OK ? ESP_OK : ESP_FAIL;
    }
    CHECK_EQUAL_INT(SQUID_METALIO_PLUS_EXPANDER_ADDRESS, (int)(uintptr_t)device);
    CHECK_EQUAL_INT(3, (int)byte_count);
    if (bytes[0] != 2) return ESP_OK; /* polarity and direction: not simulated */
    fake_expander.outputs = (uint16_t)(bytes[1] | (bytes[2] << 8));
    fake_expander.output_writes++;
    fake_set_control_lines(NULL, (fake_expander.outputs & SQUID_METALIO_PLUS_EXPANDER_WAKEUP) != 0,
                           (fake_expander.outputs & SQUID_METALIO_PLUS_EXPANDER_PWRUP) != 0,
                           (fake_expander.outputs & SQUID_METALIO_PLUS_EXPANDER_VCOM_CTRL) != 0);
    if (fake_expander.lose_replies_after > 0) {
        fake_expander.lose_replies_after--;
    } else if (fake_expander.lose_replies > 0) {
        fake_expander.lose_replies--;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t* bytes, size_t byte_count,
                                      uint8_t* reply, size_t reply_size, int timeout_ms) {
    (void)byte_count;
    (void)timeout_ms;
    if ((uintptr_t)device == SQUID_TPS65185_I2C_ADDRESS) {
        return fake_read_register(NULL, bytes[0], reply) == SQUID_OK ? ESP_OK : ESP_FAIL;
    }
    CHECK_EQUAL_INT(2, (int)reply_size);
    uint16_t inputs = fake.rails_up ? SQUID_METALIO_PLUS_EXPANDER_POWER_GOOD : 0;
    reply[0] = (uint8_t)inputs;
    reply[1] = (uint8_t)(inputs >> 8);
    return ESP_OK;
}

static squid_tps65185_power_config_t test_config(void) {
    squid_tps65185_power_config_t config = {
        .chip = {.read_register = fake_read_register, .write_register = fake_write_register},
        .set_control_lines = fake_set_control_lines,
        .read_power_good = fake_read_power_good,
        .set_output_enable = fake_set_output_enable,
        .vcom_millivolts = 1200,
    };
    return config;
}

/* Starts with the chip still on, as after a crash while powered. */
static squid_tps65185_power_t* create_power(void) {
    memset(&fake, 0, sizeof(fake));
    fake.wakeup = fake.power_up = fake.vcom_control = fake.rails_up = true;
    fake.shortest_disable_to_drop_us = INT64_MAX;
    stub_timer_start_fails = false;
    squid_tps65185_power_config_t config = test_config();
    squid_tps65185_power_t* power = NULL;
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_create(&config, &power));
    return power;
}

/* ---- tests ---- */

static void test_create_switches_the_chip_off(void) {
    squid_tps65185_power_t* power = create_power();
    CHECK(!fake.rails_up && !fake.wakeup && !fake.vcom_control);
    CHECK(!squid_tps65185_power_is_powered(power));
    squid_tps65185_power_destroy(power);
    CHECK(stub_timers == NULL);

    squid_tps65185_power_config_t no_vcom = test_config();
    no_vcom.vcom_millivolts = 0;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_tps65185_power_create(&no_vcom, &power));
}

static void test_power_on_then_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK(fake.rails_up && fake.vcom_control && !fake.outputs_enabled);
    CHECK_EQUAL_INT(0xE4, fake.registers[SQUID_TPS65185_REGISTER_UP_SEQUENCE_0]);
    CHECK_EQUAL_INT(0x55, fake.registers[SQUID_TPS65185_REGISTER_UP_SEQUENCE_1]);
    CHECK_EQUAL_INT(1200, vcom_register_millivolts());
    ops.set_output_enable(ops.context, true);
    CHECK_EQUAL_INT(SQUID_OK, ops.check_power(ops.context));
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_set_vcom_millivolts(power, 2050));
    CHECK_EQUAL_INT(2050, vcom_register_millivolts());

    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK(!fake.rails_up && !fake.wakeup && !fake.outputs_enabled);
    CHECK_EQUAL_INT(0, fake.rails_dropped_enabled);
    CHECK(fake.shortest_disable_to_drop_us >= 12);
    CHECK_EQUAL_INT(SQUID_ERR_POWER, ops.check_power(ops.context));
    squid_tps65185_power_destroy(power);
}

static void test_failed_power_on_retries_and_ends_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    fake.power_good_fails = true;
    CHECK(ops.power_on(ops.context) != SQUID_OK);
    CHECK_EQUAL_INT(4, fake.power_ups);
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));

    /* Without the time limit the panel must not stay on. */
    fake.power_good_fails = false;
    stub_timer_start_fails = true;
    CHECK(ops.power_on(ops.context) != SQUID_OK);
    CHECK(!fake.rails_up);
    stub_timer_start_fails = false;
    squid_tps65185_power_destroy(power);
}

static void test_time_limit_switches_the_panel_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    advance_time_us(9900000);
    CHECK(fake.rails_up);
    advance_time_us(200000);
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    squid_tps65185_power_destroy(power);
}

/* Rails held between updates with VCOM off. */
static void test_vcom_off_while_the_rails_are_held(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    CHECK_EQUAL_INT(SQUID_ERR_STATE, squid_tps65185_power_set_vcom_enabled(power, true));
    fake.slept_while_powering = 0; /* create switches off a chip that was left on */
    ops.power_on(ops.context);
    ops.set_output_enable(ops.context, true);
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_set_vcom_enabled(power, false));
    CHECK(fake.rails_up && !fake.vcom_control && !fake.outputs_enabled);
    CHECK_EQUAL_INT(0x2F, fake.registers[SQUID_TPS65185_REGISTER_ENABLE]);

    /* A VCOM fault bit is no fault now, and calibration needs VCOM driven. */
    fake.registers[SQUID_TPS65185_REGISTER_INTERRUPT_2] = SQUID_TPS65185_INTERRUPT_2_VCOM_FAULT;
    CHECK_EQUAL_INT(SQUID_OK, ops.check_power(ops.context));
    squid_tps65185_vcom_calibration_t calibration;
    CHECK_EQUAL_INT(SQUID_ERR_STATE, squid_tps65185_power_calibrate_vcom(power, NULL, fake_scan_null_frames, NULL,
                                                                     &calibration));

    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_set_vcom_enabled(power, true));
    CHECK(fake.rails_up && fake.vcom_control && !fake.outputs_enabled);
    CHECK_EQUAL_INT(0x3F, fake.registers[SQUID_TPS65185_REGISTER_ENABLE]);
    CHECK_EQUAL_INT(1200, vcom_register_millivolts());
    CHECK_EQUAL_INT(1, fake.power_ups);

    /* From the held state too, the power-down is complete and in order. */
    squid_tps65185_power_set_vcom_enabled(power, false);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK(!fake.rails_up && !fake.wakeup);
    CHECK_EQUAL_INT(0, fake.rails_dropped_enabled);
    CHECK_EQUAL_INT(0, fake.slept_while_powering);
    /* The next power-on drives VCOM again. */
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK(fake.vcom_control);
    squid_tps65185_power_destroy(power);
}

static void test_vcom_switch_failures_power_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    /* VCOM_CTRL cannot be lowered: the STANDBY bit takes everything down. */
    ops.power_on(ops.context);
    fake.lines_fail = true;
    CHECK(squid_tps65185_power_set_vcom_enabled(power, false) != SQUID_OK);
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    fake.lines_fail = false;

    /* The rails dropped while VCOM was off. */
    ops.power_on(ops.context);
    squid_tps65185_power_set_vcom_enabled(power, false);
    fake.power_good_fails = true;
    CHECK_EQUAL_INT(SQUID_ERR_POWER, squid_tps65185_power_set_vcom_enabled(power, true));
    CHECK(!fake.rails_up && !fake.vcom_control);
    fake.power_good_fails = false;

    /* A rail undervoltage while VCOM was off. */
    ops.power_on(ops.context);
    squid_tps65185_power_set_vcom_enabled(power, false);
    fake.registers[SQUID_TPS65185_REGISTER_INTERRUPT_2] = SQUID_TPS65185_INTERRUPT_2_VPOS_UNDERVOLTAGE;
    CHECK_EQUAL_INT(SQUID_ERR_POWER, squid_tps65185_power_set_vcom_enabled(power, true));
    CHECK(!fake.rails_up);
    squid_tps65185_power_destroy(power);
}

/* Updates in quick succession must not run into the limit, a hung task must. */
/* Outputs that may still be on: no rails on them, no rails held, and rails that
 * are up come down all the same. */
static void test_outputs_that_stay_on(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    fake.output_disable_fails = true;
    CHECK_EQUAL_INT(SQUID_ERR_IO, ops.power_on(ops.context));
    CHECK_EQUAL_INT(0, fake.power_ups);
    fake.output_disable_fails = false;
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK_EQUAL_INT(SQUID_OK, ops.set_output_enable(ops.context, true));
    fake.output_disable_fails = true;
    CHECK_EQUAL_INT(SQUID_ERR_IO, ops.set_output_enable(ops.context, false));
    CHECK_EQUAL_INT(SQUID_ERR_IO, ops.set_vcom_enabled(ops.context, false));
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    fake.output_disable_fails = false;
    squid_tps65185_power_destroy(power);
}

static void test_vcom_switching_restarts_the_time_limit(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    for (int update = 0; update < 10; update++) {
        CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_set_vcom_enabled(power, true)); /* already on the first time */
        advance_time_us(4000000);
        CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_set_vcom_enabled(power, false));
        advance_time_us(4000000);
    }
    CHECK(fake.rails_up);
    CHECK_EQUAL_INT(1, fake.power_ups);
    advance_time_us(6100000); /* 10 s after the last call */
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    CHECK_EQUAL_INT(SQUID_ERR_STATE, squid_tps65185_power_set_vcom_enabled(power, true));
    squid_tps65185_power_destroy(power);
}

static void test_fault_powers_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.registers[SQUID_TPS65185_REGISTER_INTERRUPT_2] = SQUID_TPS65185_INTERRUPT_2_VCOM_FAULT;
    CHECK_EQUAL_INT(SQUID_ERR_POWER, ops.check_power(ops.context));
    CHECK(!fake.rails_up);
    squid_tps65185_power_destroy(power);
}

static void test_power_off_falls_back_to_the_standby_bit(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.lines_fail = true;
    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    fake.lines_fail = false;
    squid_tps65185_power_destroy(power);
}

static void test_power_off_that_fails_is_retried(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.lines_fail = fake.registers_fail = true;
    CHECK_EQUAL_INT(SQUID_ERR_IO, ops.power_off(ops.context));
    CHECK(fake.rails_up && squid_tps65185_power_is_powered(power)); /* and it says so */
    advance_time_us(1000000);
    CHECK(fake.rails_up);
    fake.lines_fail = fake.registers_fail = false;
    advance_time_us(200000);
    CHECK(!fake.rails_up && !squid_tps65185_power_is_powered(power));
    squid_tps65185_power_destroy(power);
}

/* A power-on that gets through ends the retrying of an earlier power-off. */
static void test_power_on_after_a_failed_power_off(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.lines_fail = fake.registers_fail = true;
    CHECK(ops.power_off(ops.context) != SQUID_OK);
    fake.lines_fail = fake.registers_fail = false;
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK_EQUAL_INT(SQUID_OK, ops.set_vcom_enabled(ops.context, false));
    CHECK(fake.rails_up && !fake.vcom_control);
    advance_time_us(1000000);
    CHECK(fake.rails_up);
    squid_tps65185_power_destroy(power);
}

/* A VCOM that could not be written is not driven later either. */
static void test_vcom_write_failure_keeps_the_old_vcom(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.registers_fail = true;
    CHECK_EQUAL_INT(SQUID_ERR_IO, ops.set_vcom_millivolts(ops.context, 2000));
    fake.registers_fail = false;
    ops.power_off(ops.context);
    ops.power_on(ops.context);
    CHECK_EQUAL_INT(1200, vcom_register_millivolts());
    squid_tps65185_power_destroy(power);
}

static void test_calibration_finds_the_panel_vcom(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    squid_tps65185_vcom_calibration_t calibration;
    CHECK_EQUAL_INT(SQUID_ERR_STATE, squid_tps65185_power_calibrate_vcom(power, NULL, fake_scan_null_frames, NULL,
                                                                     &calibration));
    ops.power_on(ops.context);
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_calibrate_vcom(power, NULL, fake_scan_null_frames, NULL,
                                                              &calibration));
    /* 10 mV readings, 20 % drift: each point is good to about 50 mV. */
    CHECK(abs(calibration.estimate.estimate_millivolts - (int)PANEL_VCOM_MILLIVOLTS) <= 50);
    CHECK(calibration.duration_us < 10000000); /* within the default time limit */
    CHECK(!fake.vcom_floating);
    CHECK_EQUAL_INT(1200, vcom_register_millivolts()); /* driven as before */
    CHECK(fake.rails_up);
    squid_tps65185_power_destroy(power);
    CHECK(!fake.rails_up && stub_timers == NULL);
}

/* The context counts the scans left before the chip stops answering. */
static squid_err_t scan_null_frames_then_lose_the_chip(void* context, int frame_count) {
    int* scans_left = context;
    if (--*scans_left <= 0) fake.registers_fail = true;
    return fake_scan_null_frames(NULL, frame_count);
}

/* A test level never outlives a calibration, wherever the chip stops answering. */
static void test_calibration_that_loses_the_chip_keeps_the_old_vcom(void) {
    const int all_scans = 1000000;
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    squid_tps65185_vcom_calibration_t calibration;
    int scans_left = all_scans;
    ops.power_on(ops.context);
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_calibrate_vcom(power, NULL, scan_null_frames_then_lose_the_chip,
                                                              &scans_left, &calibration));
    const int scan_count = all_scans - scans_left;
    CHECK(scan_count > 0);
    for (int failing_scan = 1; failing_scan <= scan_count; failing_scan++) {
        scans_left = failing_scan;
        CHECK_EQUAL_INT(SQUID_ERR_IO, squid_tps65185_power_calibrate_vcom(
                                          power, NULL, scan_null_frames_then_lose_the_chip, &scans_left, &calibration));
        fake.registers_fail = false;
        ops.power_off(ops.context);
        CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
        CHECK_EQUAL_INT(1200, vcom_register_millivolts());
    }
    squid_tps65185_power_destroy(power);
}

/* The optional functions a display uses (squid_display.h). */
/* A reading waits for its own conversion, whatever CONV_END says meanwhile. */
static void test_temperature_is_never_the_previous_reading(void) {
    memset(&fake, 0, sizeof(fake));
    fake.wakeup = true;
    const squid_tps65185_t chip = {
        .context = NULL,
        .read_register = fake_read_register,
        .write_register = fake_write_register,
    };
    for (int done_early = 0; done_early < 2; done_early++) {
        fake.conversion_done_early = done_early != 0;
        fake.registers[SQUID_TPS65185_REGISTER_TEMPERATURE] = 0;
        fake.temperature_celsius = -7;
        int celsius = 0;
        CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_read_temperature(&chip, &celsius));
        CHECK_EQUAL_INT(-7, celsius);
    }
}

static void test_display_operations(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    int millivolts = 0;
    CHECK_EQUAL_INT(SQUID_OK, ops.measure_vcom(ops.context, fake_scan_null_frames, NULL, &millivolts));
    CHECK(abs(millivolts - (int)PANEL_VCOM_MILLIVOLTS) <= 50);
    CHECK_EQUAL_INT(SQUID_OK, ops.set_vcom_millivolts(ops.context, 2000));
    CHECK_EQUAL_INT(2000, vcom_register_millivolts());
    CHECK_EQUAL_INT(SQUID_OK, ops.set_vcom_enabled(ops.context, false));
    CHECK(fake.rails_up && !fake.vcom_control);
    squid_tps65185_power_destroy(power);
}

/* The way a display creates the supply. */
static void test_create_with_display_options(void) {
    squid_tps65185_power_destroy(create_power()); /* resets the simulated chip */
    squid_tps65185_power_config_t config = test_config();
    squid_power_options_t options = {.vcom_millivolts = 1900, .power_on_limit_ms = 60000};
    squid_power_ops_t ops;
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_create_ops(&config, &options, &ops));
    ops.power_on(ops.context);
    CHECK_EQUAL_INT(1900, vcom_register_millivolts());
    advance_time_us(59000 * 1000LL);
    CHECK(fake.rails_up);
    advance_time_us(2000 * 1000LL);
    CHECK(!fake.rails_up);
    ops.power_on(ops.context);
    ops.destroy(ops.context);
    CHECK(!fake.rails_up && stub_timers == NULL);

    /* The board's VCOM when none is given, and the longer of the two limits. */
    options.vcom_millivolts = 0;
    const uint32_t board_limits_ms[] = {5000, 80000};
    for (int index = 0; index < 2; index++) {
        config.power_on_limit_ms = board_limits_ms[index];
        int longer_ms = index == 0 ? 60000 : 80000;
        CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_create_ops(&config, &options, &ops));
        ops.power_on(ops.context);
        CHECK_EQUAL_INT(1200, vcom_register_millivolts());
        advance_time_us((longer_ms - 1000) * 1000LL);
        CHECK(fake.rails_up);
        advance_time_us(2000 * 1000LL);
        CHECK(!fake.rails_up);
        ops.destroy(ops.context);
    }

    options.vcom_millivolts = SQUID_TPS65185_VCOM_MAX_MILLIVOLTS + 1;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_tps65185_create_ops(&config, &options, &ops));
    CHECK(stub_timers == NULL);
}

/* The examples' board, ready for its power functions to be used. */
static squid_power_ops_t create_example_board_power(int vcom_millivolts) {
    const squid_board_t* board = &squid_board_metalio_plus;
    const squid_power_options_t options = {.vcom_millivolts = vcom_millivolts, .power_on_limit_ms = 60000};
    squid_power_ops_t ops = {0};
    CHECK_EQUAL_INT(SQUID_OK, board->prepare(board->context));
    CHECK_EQUAL_INT(SQUID_OK, board->create_power(board->context, &options, &ops));
    return ops;
}

static void test_example_board_creates_its_power(void) {
    squid_tps65185_power_destroy(create_power());
    squid_power_ops_t ops = create_example_board_power(1900);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK_EQUAL_INT(1900, vcom_register_millivolts());
    ops.destroy(ops.context);
    CHECK(!fake.rails_up && stub_timers == NULL);

    ops = create_example_board_power(0); /* a second time, on the same I2C bus */
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK_EQUAL_INT(SQUID_METALIO_PLUS_DEFAULT_VCOM_MILLIVOLTS, vcom_register_millivolts());
    ops.destroy(ops.context);
}

/* One misread point must not become a VCOM: the calibration says so instead. */
static void test_calibration_rejects_a_misread_point(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    fake.misread_acquisition = 6; /* after the float from the last level */
    fake.misread_millivolts = 50.0;
    squid_tps65185_vcom_calibration_t calibration;
    CHECK_EQUAL_INT(SQUID_ERR_MEASUREMENT, squid_tps65185_power_calibrate_vcom(power, NULL, fake_scan_null_frames,
                                                                           NULL, &calibration));
    CHECK(calibration.estimate.estimate_millivolts > (int)PANEL_VCOM_MILLIVOLTS + 150); /* wrong, but in range */
    CHECK(calibration.estimate.estimate_millivolts < 3000);
    CHECK_EQUAL_INT(1200, vcom_register_millivolts());
    squid_tps65185_power_destroy(power);
}

/* charge_frames 0 means none: the scanner is never asked for 0 frames. */
static squid_err_t scan_at_least_one_null_frame(void* context, int frame_count) {
    CHECK(frame_count > 0);
    return fake_scan_null_frames(context, frame_count);
}

static void test_calibration_without_charge_frames(void) {
    squid_tps65185_power_t* power = create_power();
    squid_power_ops_t ops = squid_tps65185_power_ops(power);
    ops.power_on(ops.context);
    squid_tps65185_vcom_calibration_config_t config = SQUID_TPS65185_VCOM_CALIBRATION_DEFAULTS;
    config.charge_frames = 0;
    squid_tps65185_vcom_calibration_t calibration;
    CHECK_EQUAL_INT(SQUID_OK, squid_tps65185_power_calibrate_vcom(power, &config, scan_at_least_one_null_frame, NULL,
                                                              &calibration));
    squid_tps65185_power_destroy(power);
}

/*
 * An expander write can take effect and still report failure (the reply is
 * lost). The board must not then skip a later write because it "knows" the
 * outputs are already there: here the rails are up after a power-on whose
 * PWRUP writes all reported failure, and power-off must take PWRUP and
 * VCOM_CTRL down before WAKEUP.
 */
static void test_expander_is_written_again_after_a_failure(void) {
    memset(&fake, 0, sizeof(fake));
    memset(&fake_expander, 0, sizeof(fake_expander));
    squid_power_ops_t ops = create_example_board_power(1200);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context));
    CHECK(fake.rails_up);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK(!fake.rails_up && !fake.wakeup);
    CHECK_EQUAL_INT(0, fake.slept_while_powering);

    fake_expander.output_writes = 0;
    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK_EQUAL_INT(2, fake_expander.output_writes); /* standby, sleep */
    fake_expander.output_writes = 0;
    squid_tps65185_power_set_vcom_millivolts(ops.context, 1200);
    CHECK_EQUAL_INT(0, fake_expander.output_writes);

    /* The writes of a power-on are WAKEUP, then PWRUP with VCOM_CTRL, tried
     * three times. */
    fake_expander.lose_replies_after = 1;
    fake_expander.lose_replies = 3;
    fake.power_ups = 0;
    CHECK_EQUAL_INT(SQUID_OK, ops.power_on(ops.context)); /* a later attempt succeeds */
    CHECK_EQUAL_INT(2, fake.power_ups);
    CHECK_EQUAL_INT(0, fake.slept_while_powering);
    CHECK_EQUAL_INT(SQUID_OK, ops.power_off(ops.context));
    CHECK(!fake.rails_up && !fake.wakeup);
    ops.destroy(ops.context);
    CHECK(stub_timers == NULL);
}

int main(void) {
    printf("test_tps65185_power\n");
    RUN_TEST(test_create_switches_the_chip_off);
    RUN_TEST(test_power_on_then_off);
    RUN_TEST(test_failed_power_on_retries_and_ends_off);
    RUN_TEST(test_time_limit_switches_the_panel_off);
    RUN_TEST(test_vcom_off_while_the_rails_are_held);
    RUN_TEST(test_vcom_switch_failures_power_off);
    RUN_TEST(test_outputs_that_stay_on);
    RUN_TEST(test_vcom_switching_restarts_the_time_limit);
    RUN_TEST(test_fault_powers_off);
    RUN_TEST(test_power_off_falls_back_to_the_standby_bit);
    RUN_TEST(test_power_off_that_fails_is_retried);
    RUN_TEST(test_power_on_after_a_failed_power_off);
    RUN_TEST(test_vcom_write_failure_keeps_the_old_vcom);
    RUN_TEST(test_calibration_finds_the_panel_vcom);
    RUN_TEST(test_calibration_that_loses_the_chip_keeps_the_old_vcom);
    RUN_TEST(test_temperature_is_never_the_previous_reading);
    RUN_TEST(test_display_operations);
    RUN_TEST(test_create_with_display_options);
    RUN_TEST(test_example_board_creates_its_power);
    RUN_TEST(test_calibration_rejects_a_misread_point);
    RUN_TEST(test_calibration_without_charge_frames);
    RUN_TEST(test_expander_is_written_again_after_a_failure);
    return test_summary();
}
