/** @file
 * squid: TI TPS65185 e-paper power chip, register access (ESP-IDF only).
 *
 * The chip makes the panel's high voltage rails (VPOS/VNEG for the sources,
 * VGH/VGL for the gates, VDDH/VEE) and VCOM. Besides I2C it has three
 * control inputs and a power-good output:
 *
 *   WAKEUP     high: the chip is awake (standby) and answers on I2C
 *   PWRUP      rising edge: start the power-up sequence
 *   VCOM_CTRL  high: drive VCOM
 *   PWR_GOOD   output: high when all rails are up
 *
 * How those lines are wired is board specific (on the tested board they
 * hang off an I2C port expander), so this file only does the register
 * side; squid_tps65185_power.h sequences the lines through the board.
 *
 * Registers are reached through an squid_tps65185_t: two functions that read
 * and write one register. squid_tps65185_on_i2c_device() makes one for an
 * ESP-IDF I2C device; an application that owns the I2C bus through another
 * driver (Arduino Wire, with its own lock) passes its own functions instead.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "driver/i2c_master.h"
#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 7-bit I2C address of the TPS65185. */
#define SQUID_TPS65185_I2C_ADDRESS 0x68

/** Register access: one register read or written per call. */
typedef struct {
    void* context; /**< passed to both functions */
    /** Reads one register into `value_out`. */
    squid_err_t (*read_register)(void* context, uint8_t register_address, uint8_t* value_out);
    /** Writes one register. */
    squid_err_t (*write_register)(void* context, uint8_t register_address, uint8_t value);
} squid_tps65185_t;

/* Registers. */
#define SQUID_TPS65185_REGISTER_TEMPERATURE 0x00   /**< TMST_VALUE: signed °C */
#define SQUID_TPS65185_REGISTER_ENABLE 0x01         /**< ENABLE: rail enables, ACTIVE, STANDBY */
#define SQUID_TPS65185_REGISTER_VCOM_LOW 0x03      /**< VCOM1: VCOM[7:0] in 10 mV steps */
#define SQUID_TPS65185_REGISTER_VCOM_HIGH 0x04     /**< VCOM2: bit 0 = VCOM[8] */
#define SQUID_TPS65185_REGISTER_INTERRUPT_1 0x07   /**< INT1: events, cleared by reading */
#define SQUID_TPS65185_REGISTER_INTERRUPT_2 0x08   /**< INT2: rail faults, cleared by reading */
#define SQUID_TPS65185_REGISTER_UP_SEQUENCE_0 0x09 /**< UPSEQ0: rail order */
#define SQUID_TPS65185_REGISTER_UP_SEQUENCE_1 0x0A /**< UPSEQ1: delays between rails */
#define SQUID_TPS65185_REGISTER_TEMPERATURE_CONTROL 0x0D /**< TMST1 */
#define SQUID_TPS65185_REGISTER_POWER_GOOD 0x0F     /**< PG: one power-good bit per rail */
#define SQUID_TPS65185_REGISTER_REVISION 0x10       /**< REVID: chip revision */

/** ENABLE: V3P3, VCOM, VDDH, VPOS, VEE and VNEG on (what the tested board's
 * vendor firmware writes). */
#define SQUID_TPS65185_ENABLE_ALL_RAILS 0x3F
#define SQUID_TPS65185_ENABLE_VCOM 0x10 /**< ENABLE: VCOM_EN, the VCOM amplifier's bit */

/** ENABLE: STANDBY set, every enable cleared. The rails power down in the
 * DWNSEQx order, as on a falling PWRUP (datasheet section 8.3.1, power-down;
 * the bit table in 8.6.2 repeats the ACTIVE text by mistake). */
#define SQUID_TPS65185_ENABLE_STANDBY 0x40

/** POWER_GOOD: the bits that must all be set once the rails are up. */
#define SQUID_TPS65185_POWER_GOOD_ALL_RAILS 0xFA

/* TMST1 bits. */
#define SQUID_TPS65185_TEMPERATURE_START 0x80      /**< READ_THERM: start a conversion */
#define SQUID_TPS65185_TEMPERATURE_CONVERSION_DONE 0x20 /**< CONV_END */

/* VCOM2 bits (datasheet SLVSAQ8G, table 7). Bit 0 is VCOM[8]. */
#define SQUID_TPS65185_VCOM2_ACQUIRE 0x80        /**< ACQ: start a kick-back measurement */
#define SQUID_TPS65185_VCOM2_HIGH_IMPEDANCE 0x20 /**< HiZ: disconnect the VCOM amplifier */
#define SQUID_TPS65185_VCOM2_AVERAGE_SHIFT 3     /**< AVG[1:0]: 0 = 1, 1 = 2, 2 = 4, 3 = 8 */
/* Bit 6 (PROG) writes VCOM into the chip's nonvolatile memory. squid never
 * sets it: the measured value is only used for the current session. */

/* INT1 bits (datasheet SLVSAQ8G, INT1 register table). Reading INT1 clears them. */
#define SQUID_TPS65185_INTERRUPT_1_TEMPERATURE_CHANGE 0x80 /**< DTX: thermistor changed by 2 °C or more */
#define SQUID_TPS65185_INTERRUPT_1_THERMAL_SHUTDOWN 0x40   /**< TSD: the chip shut its rails down */
#define SQUID_TPS65185_INTERRUPT_1_THERMAL_WARNING 0x20    /**< HOT: close to thermal shutdown */
#define SQUID_TPS65185_INTERRUPT_1_THERMISTOR_HOT 0x10     /**< TMST_HOT: panel thermistor above threshold */
#define SQUID_TPS65185_INTERRUPT_1_THERMISTOR_COLD 0x08    /**< TMST_COLD: panel thermistor below threshold */
#define SQUID_TPS65185_INTERRUPT_1_INPUT_UNDERVOLTAGE 0x04 /**< UVLO: VIN below 2.9 V, rails shut down */
#define SQUID_TPS65185_INTERRUPT_1_ACQUISITION_DONE 0x02   /**< ACQC */
#define SQUID_TPS65185_INTERRUPT_1_PROGRAMMING_DONE 0x01   /**< PRGC */

/* INT2 bits (datasheet SLVSAQ8G, INT2 register table). Reading INT2 clears them. */
#define SQUID_TPS65185_INTERRUPT_2_BOOST_UNDERVOLTAGE 0x80 /**< VB_UV: rails shut down */
#define SQUID_TPS65185_INTERRUPT_2_VDDH_UNDERVOLTAGE 0x40  /**< VDDH_UV: rails stay on, PWR_GOOD low */
#define SQUID_TPS65185_INTERRUPT_2_INVERTER_UNDERVOLTAGE 0x20 /**< VN_UV: rails shut down */
#define SQUID_TPS65185_INTERRUPT_2_VPOS_UNDERVOLTAGE 0x10  /**< VPOS_UV: rails stay on, PWR_GOOD low */
#define SQUID_TPS65185_INTERRUPT_2_VEE_UNDERVOLTAGE 0x08   /**< VEE_UV: rails stay on, PWR_GOOD low */
#define SQUID_TPS65185_INTERRUPT_2_VCOM_FAULT 0x04         /**< VCOMF: rails shut down */
#define SQUID_TPS65185_INTERRUPT_2_VNEG_UNDERVOLTAGE 0x02  /**< VNEG_UV: rails stay on, PWR_GOOD low */
#define SQUID_TPS65185_INTERRUPT_2_CONVERSION_DONE 0x01    /**< EOC: temperature reading ready */

/** The bits that mean a frame scanned while they were set was driven wrongly
 * (datasheet section 8.3.8): every shutdown fault, and every rail
 * undervoltage, which the chip recovers from by itself but which leaves the
 * panel underdriven meanwhile. */
#define SQUID_TPS65185_INTERRUPT_1_FAULTS \
    (SQUID_TPS65185_INTERRUPT_1_THERMAL_SHUTDOWN | SQUID_TPS65185_INTERRUPT_1_INPUT_UNDERVOLTAGE)
#define SQUID_TPS65185_INTERRUPT_2_FAULTS 0xFE /**< everything but EOC */

/** VCOM range of the 9-bit register, in millivolts (magnitude; VCOM is negative). */
#define SQUID_TPS65185_VCOM_MAX_MILLIVOLTS 5110

/** Access through an ESP-IDF I2C device at SQUID_TPS65185_I2C_ADDRESS. */
squid_tps65185_t squid_tps65185_on_i2c_device(i2c_master_dev_handle_t device);

/** Reads one register through `chip`. */
squid_err_t squid_tps65185_read_register(const squid_tps65185_t* chip, uint8_t register_address,
                                     uint8_t* value_out);
/** Writes one register through `chip`. */
squid_err_t squid_tps65185_write_register(const squid_tps65185_t* chip, uint8_t register_address,
                                      uint8_t value);

/** Rail order and delays for the next power-up (UPSEQ0, UPSEQ1). */
squid_err_t squid_tps65185_set_power_up_sequence(const squid_tps65185_t* chip, uint8_t order,
                                             uint8_t delays);

/** VCOM magnitude in millivolts (10 mV steps; 1200 means -1.20 V). */
squid_err_t squid_tps65185_set_vcom_millivolts(const squid_tps65185_t* chip, int millivolts);

/** Reads VCOM[8:0] back, in millivolts (magnitude). */
squid_err_t squid_tps65185_read_vcom_millivolts(const squid_tps65185_t* chip, int* millivolts_out);

/**
 * VCOM kick-back measurement (datasheet SLVSAQ8G section 8.3.7.1):
 *
 *   1. WAKEUP and PWRUP high: all rails up.
 *   2. Set HiZ in VCOM2: the VCOM pin floats.
 *   3. Drive the panel with the null waveform (frames of all-hold codes), so
 *      the only thing moving the floating backplane is the gate kick-back.
 *   4. Set ACQ in VCOM2: the chip converts the VCOM pin voltage, averaging
 *      `averaging_code` (0..3: 1, 2, 4 or 8) conversions.
 *   5. When done, INT1.ACQC is set and VCOM[8:0] holds the result.
 *
 * float_vcom does step 2. The backplane is a large capacitor that still
 * holds the voltage VCOM drove, so the caller then scans null frames for a
 * while (step 3) to let it settle to the kick-back level before calling
 * start (step 4); null frames keep being scanned during the conversion. poll
 * reports whether ACQC is set and the result. Reading INT1 clears all of its
 * bits, including fault bits, so a fault during the measurement is lost.
 * finish clears HiZ and writes `vcom_millivolts` (the value to drive from
 * now on, usually the measured one).
 */
squid_err_t squid_tps65185_float_vcom(const squid_tps65185_t* chip, int averaging_code);
/** Step 4: starts the acquisition (ACQ). */
squid_err_t squid_tps65185_start_kickback_measurement(const squid_tps65185_t* chip,
                                                  int averaging_code);
/** Step 5: `done_out` is true once ACQC is set; `millivolts_out` then holds the result. */
squid_err_t squid_tps65185_poll_kickback_measurement(const squid_tps65185_t* chip, bool* done_out,
                                                 int* millivolts_out);
/** Clears HiZ and drives `vcom_millivolts` from now on. */
squid_err_t squid_tps65185_finish_kickback_measurement(const squid_tps65185_t* chip,
                                                   int vcom_millivolts);

/** Polls the POWER_GOOD register until every rail reports good. */
squid_err_t squid_tps65185_wait_rails_good(const squid_tps65185_t* chip, uint32_t timeout_ms);

/**
 * Runs one thermistor conversion and returns the result. Needs the chip
 * awake (WAKEUP high) and a thermistor on its TS pin; without one the result
 * is meaningless.
 */
squid_err_t squid_tps65185_read_temperature(const squid_tps65185_t* chip, int* celsius_out);

#ifdef __cplusplus
}
#endif
