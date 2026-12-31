/*
 * First panel-powered test on the Metalio E-Ink4-Plus.
 *
 * Waits for the byte 'g' on the USB console, then:
 *   1. powers the panel and measures its VCOM (about 7 s; see
 *      run_vcom_calibration), then switches the power off again. If that
 *      fails nothing is drawn: a wrong VCOM leaves a DC voltage on the panel.
 *      Building with FIRST_LIGHT_VCOM_MILLIVOLTS set to the panel's own value
 *      (often printed on its label) skips this step.
 *   2. powers the panel (the board cuts power after 30 s) and runs a GC16
 *      update to all white, driving every pixel (the glass content is unknown,
 *      so it is assumed black: every pixel is driven toward white)
 *   3. GC16 update to an alignment pattern (see paint_pattern)
 *   4. disables the outputs and powers down
 * On any error it powers down at once. The picture stays on the glass with
 * the power off.
 *
 * FIRST_LIGHT_TEST 2 stops after the VCOM measurement. The glass is not
 * redrawn. At boot every mode prints the two temperature
 * sources the board has: the ESP32-S31's on-chip sensor and the power chip's
 * thermistor input.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

/* Which test runs: 0 = alignment pattern, 1 = gate test (half the rows
 * black, pause, half the columns black), 2 = VCOM measurement. */
#ifndef FIRST_LIGHT_TEST
#define FIRST_LIGHT_TEST 0
#endif

/* The panel's VCOM magnitude in mV, if you know it. 0: measure it first. */
#ifndef FIRST_LIGHT_VCOM_MILLIVOLTS
#define FIRST_LIGHT_VCOM_MILLIVOLTS 0
#endif

/* Frame buffers the engine rotates through while the scan streams frames. */
#define FIRST_LIGHT_FRAME_BUFFERS 3

/* Longest time the panel may stay powered: a VCOM calibration takes the most. */
#define POWER_ON_LIMIT_MS 30000

#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "esp_adc/adc_oneshot.h"
#include "soc/adc_channel.h"
#include "soc/soc_caps.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "squid_board_metalio_plus.h"
#include "squid/squid_engine.h"
#include "squid/squid_pixels.h"
#include "squid/squid_scan.h"
#include "squid/squid_metalio_waveforms.h"
#include "squid/squid_tps65185_power.h"

static const squid_panel_timing_t* panel;
static squid_power_ops_t power;
static squid_tps65185_power_t* power_chip; /* behind `power`: status, probe, calibration */

static void power_off_now(void) {
    power.power_off(power.context);
}

/* ---- power status log: one snapshot after every scanned frame ---- */

#define MAX_STATUS_SNAPSHOTS 64

typedef struct {
    const char* label;
    int frames_so_far;
    squid_err_t read_result;
    squid_tps65185_power_status_t status;
    bool output_enable_level; /* XOE pin as read back */
    bool mode_level;          /* MODE pin as read back */
} status_snapshot_t;

static status_snapshot_t status_snapshots[MAX_STATUS_SNAPSHOTS];
static int status_snapshot_count;

static void take_status_snapshot(const char* label, int frames_so_far) {
    if (status_snapshot_count >= MAX_STATUS_SNAPSHOTS) return;
    status_snapshot_t* snapshot = &status_snapshots[status_snapshot_count++];
    snapshot->label = label;
    snapshot->frames_so_far = frames_so_far;
    snapshot->read_result = squid_tps65185_power_read_status(power_chip, &snapshot->status);
    snapshot->output_enable_level = gpio_get_level(SQUID_METALIO_PLUS_GPIO_OUTPUT_ENABLE);
    snapshot->mode_level = gpio_get_level(SQUID_METALIO_PLUS_GPIO_MODE);
}

/* True when the power chip reported a fault in a snapshot taken from `first_snapshot` on. */
static bool snapshots_show_fault(int first_snapshot) {
    for (int index = first_snapshot; index < status_snapshot_count; index++) {
        const status_snapshot_t* snapshot = &status_snapshots[index];
        if (snapshot->read_result != SQUID_OK || !snapshot->status.power_good_pin ||
            (snapshot->status.interrupt_1 & SQUID_TPS65185_INTERRUPT_1_FAULTS) ||
            (snapshot->status.interrupt_2 & SQUID_TPS65185_INTERRUPT_2_FAULTS)) {
            return true;
        }
    }
    return false;
}

/* Printed after power off, so the printing does not stretch the update. */
static void print_status_snapshots(void) {
    printf("\npower status (INT1/INT2 show the events since the previous line; PG 0xFA = all rails good):\n");
    for (int index = 0; index < status_snapshot_count; index++) {
        const status_snapshot_t* snapshot = &status_snapshots[index];
        const squid_tps65185_power_status_t* status = &snapshot->status;
        printf("  %-22s frame %3d: read %d, PWR_GOOD pin %d, ENABLE 0x%02X, VCOM %d mV "
               "(power-up default %d), INT1 0x%02X, INT2 0x%02X, PG 0x%02X, XOE %d, MODE %d\n",
               snapshot->label, snapshot->frames_so_far, snapshot->read_result,
               status->power_good_pin, status->enable_register, status->vcom_millivolts,
               status->power_up_vcom_millivolts,
               status->interrupt_1, status->interrupt_2, status->power_good_register,
               snapshot->output_enable_level, snapshot->mode_level);
    }
}

/*
 * A sink that passes frames to the real one, then snapshots the power state.
 * The real sink may queue frames (the 85 Hz stream), so its wait and finish
 * calls are passed through too; a snapshot is then taken when a frame is
 * queued, which may be up to SQUID_SCAN_QUEUE_SLOTS frames before it is shown.
 */
typedef struct {
    squid_frame_sink_t scan_sink;
    const char* label;
    int frames_so_far;
} monitored_sink_t;

static squid_err_t monitored_scan_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                                      int repeat_count) {
    monitored_sink_t* monitored = context;
    squid_err_t result = monitored->scan_sink.scan_frame(monitored->scan_sink.context, drive_rows,
                                                       row_count, repeat_count);
    monitored->frames_so_far += repeat_count;
    take_status_snapshot(monitored->label, monitored->frames_so_far);
    return result;
}

static squid_err_t monitored_wait_until_pending(void* context, int pending_calls_allowed) {
    monitored_sink_t* monitored = context;
    return monitored->scan_sink.wait_until_pending(monitored->scan_sink.context, pending_calls_allowed);
}

static squid_err_t monitored_finish(void* context) {
    monitored_sink_t* monitored = context;
    return monitored->scan_sink.finish(monitored->scan_sink.context);
}

/*
 * Waits until 'g' arrives on the USB console. Polls the console's own
 * non-blocking input: ESP-IDF 6.1's USB serial driver locked up in an
 * interrupt storm on the S31 when installed for this.
 */
static void wait_for_go(void) {
    int64_t last_prompt_us = -10000000;
    for (;;) {
        if (esp_timer_get_time() - last_prompt_us > 3000000) {
            printf("first light: panel power is OFF. Send 'g' to power the panel and draw.\n");
            fflush(stdout);
            last_prompt_us = esp_timer_get_time();
        }
        int character = fgetc(stdin);
        if (character == 'g') return;
        if (character == EOF) clearerr(stdin);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---- Temperature sources (read with the panel unpowered) ---- */

/*
 * epdiy (and the copy in the Metalio firmware) has a TMP36-style analog
 * sensor routine on ADC1 channel 7, GPIO49 on the S31. Is anything there?
 * Read the pin floating, with the weak internal pull-up and with the
 * pull-down: an unconnected pin follows the pull (near 0 or near full
 * scale); a sensor output (low impedance) barely moves.
 */
static void probe_analog_temperature_pin(void) {
    const int gpio_number = ADC1_CHANNEL_7_GPIO_NUM;
    adc_oneshot_unit_handle_t adc = NULL;
    adc_oneshot_unit_init_cfg_t unit_config = {.unit_id = ADC_UNIT_1};
    adc_oneshot_chan_cfg_t channel_config = {.atten = ADC_ATTEN_DB_0, .bitwidth = ADC_BITWIDTH_DEFAULT};
    if (adc_oneshot_new_unit(&unit_config, &adc) != ESP_OK ||
        adc_oneshot_config_channel(adc, ADC_CHANNEL_7, &channel_config) != ESP_OK) {
        printf("analog pin probe: ADC setup failed\n");
        if (adc) adc_oneshot_del_unit(adc);
        return;
    }
    const struct {
        const char* name;
        gpio_pull_mode_t pull;
    } pulls[] = {{"floating", GPIO_FLOATING}, {"pull-up", GPIO_PULLUP_ONLY},
                 {"pull-down", GPIO_PULLDOWN_ONLY}, {"floating again", GPIO_FLOATING}};
    const int full_scale = (1 << SOC_ADC_RTC_MAX_BITWIDTH) - 1; /* the default width */
    printf("analog pin probe: ADC1 channel 7 = GPIO%d, raw 0..%d (0 dB: the only attenuation the S31 has)\n",
           gpio_number, full_scale);
    for (size_t index = 0; index < sizeof(pulls) / sizeof(pulls[0]); index++) {
        gpio_set_pull_mode((gpio_num_t)gpio_number, pulls[index].pull);
        vTaskDelay(pdMS_TO_TICKS(20));
        int64_t sum = 0;
        int minimum = INT32_MAX;
        int maximum = -1;
        const int sample_count = 32;
        for (int sample = 0; sample < sample_count; sample++) {
            int raw = 0;
            adc_oneshot_read(adc, ADC_CHANNEL_7, &raw);
            sum += raw;
            if (raw < minimum) minimum = raw;
            if (raw > maximum) maximum = raw;
        }
        printf("analog pin probe: %-14s mean raw %6d = %3d%% of full scale (min %6d, max %6d)\n",
               pulls[index].name, (int)(sum / sample_count),
               (int)(sum / sample_count * 100 / full_scale), minimum, maximum);
    }
    gpio_set_pull_mode((gpio_num_t)gpio_number, GPIO_FLOATING);
    adc_oneshot_del_unit(adc);
}

static void print_temperatures(void) {
    /* The S31 die: self-heating makes it read above the room, so a hint only. */
    temperature_sensor_handle_t die_sensor = NULL;
    temperature_sensor_config_t die_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    float die_celsius = 0;
    esp_err_t die_result = temperature_sensor_install(&die_config, &die_sensor);
    if (die_result == ESP_OK) die_result = temperature_sensor_enable(die_sensor);
    if (die_result == ESP_OK) die_result = temperature_sensor_get_celsius(die_sensor, &die_celsius);
    if (die_sensor) {
        temperature_sensor_disable(die_sensor);
        temperature_sensor_uninstall(die_sensor);
    }
    if (die_result == ESP_OK) {
        printf("temperature: ESP32-S31 on-chip sensor %.1f C\n", die_celsius);
    } else {
        printf("temperature: ESP32-S31 on-chip sensor failed (%s)\n", esp_err_to_name(die_result));
    }

    /* The TPS65185 TS input (wakes the chip into standby; no rails). */
    uint8_t revision = 0;
    int thermistor_celsius = -100;
    squid_err_t probe_result = squid_tps65185_power_probe(power_chip, &revision, &thermistor_celsius);
    printf("temperature: TPS65185 (revision 0x%02X) thermistor input: result %d, %d C\n", revision,
           probe_result, thermistor_celsius);
}

/* ---- VCOM measurement ---- */

typedef struct {
    squid_scan_t* scan;
    const uint8_t** hold_rows; /* every row points at one all-hold row */
} null_frame_scanner_t;

static squid_err_t scan_null_frames(void* context, int frame_count) {
    null_frame_scanner_t* scanner = context;
    return squid_scan_frame(scanner->scan, scanner->hold_rows, panel->height, frame_count);
}

/*
 * VCOM calibration (squid_tps65185_power_calibrate_vcom, default settings): drift
 * tests from three start levels and a line fit through them. The board logs
 * each point and the estimate. The panel must be powered; it is off afterwards.
 * On success the estimate is what the board drives from the next power-up.
 */
static squid_err_t run_vcom_calibration(squid_scan_t* scan) {
    size_t row_bytes = (size_t)panel->width / 4;
    uint8_t* hold_row = heap_caps_aligned_calloc(16, 1, row_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    const uint8_t** hold_rows = heap_caps_malloc(sizeof(uint8_t*) * panel->height, MALLOC_CAP_INTERNAL);
    if (!hold_row || !hold_rows) {
        power_off_now();
        heap_caps_free(hold_rows);
        heap_caps_free(hold_row);
        return SQUID_ERR_NO_MEM;
    }
    for (int row = 0; row < panel->height; row++) hold_rows[row] = hold_row; /* SQUID_DRIVE_HOLD = 0 */
    null_frame_scanner_t scanner = {.scan = scan, .hold_rows = hold_rows};

    squid_tps65185_vcom_calibration_t calibration;
    squid_err_t result = squid_tps65185_power_calibrate_vcom(power_chip, NULL, scan_null_frames, &scanner, &calibration);
    take_status_snapshot("after VCOM calibration", 0);
    power_off_now();
    for (int index = 0; index < calibration.point_count; index++) {
        printf("VCOM point %d: start %4d mV, drift %+d mV\n", index, calibration.points[index].start_millivolts,
               calibration.points[index].drift_millivolts);
    }
    printf("VCOM calibration: result %d, estimate %d mV, slope %d per mille, crossing error %d mV, %lu ms\n",
           result, calibration.estimate.estimate_millivolts, calibration.estimate.slope_permille,
           calibration.estimate.crossing_error_millivolts, (unsigned long)(calibration.duration_us / 1000));
    heap_caps_free(hold_rows);
    heap_caps_free(hold_row);
    if (result == SQUID_OK) {
        result = squid_tps65185_power_set_vcom_millivolts(power_chip, calibration.estimate.estimate_millivolts);
    }
    return result;
}

static void fill_rectangle(uint8_t* image, int left, int top, int width, int height, uint8_t level) {
    size_t row_bytes = (size_t)panel->width / 2;
    for (int row = top; row < top + height; row++) {
        for (int column = left; column < left + width; column++) {
            squid_level_set(image + (size_t)row * row_bytes, column, level);
        }
    }
}

/*
 * The alignment pattern, in panel coordinates (column along the source
 * drivers, row along the gate lines; row 0 is scanned first):
 *   - an 8-pixel black border on all four sides: a row offset would cut the
 *     top or bottom border, a column problem the left or right one
 *   - a 160 x 160 black square at row 0, column 0: shows where the origin is
 *   - a 80 x 80 black square at the far corner (last row, last column)
 *   - a 16-step gray ramp, black to white, across the middle
 *   - a 2-pixel checkerboard block: shows that neighbouring pixels and rows
 *     land where they should
 */
static void paint_pattern(uint8_t* image) {
    int width = panel->width;
    int height = panel->height;
    memset(image, 0xFF, (size_t)width / 2 * height);
    const int border = 8;
    fill_rectangle(image, 0, 0, width, border, SQUID_LEVEL_BLACK);
    fill_rectangle(image, 0, height - border, width, border, SQUID_LEVEL_BLACK);
    fill_rectangle(image, 0, 0, border, height, SQUID_LEVEL_BLACK);
    fill_rectangle(image, width - border, 0, border, height, SQUID_LEVEL_BLACK);
    fill_rectangle(image, 0, 0, 160, 160, SQUID_LEVEL_BLACK);
    fill_rectangle(image, width - 80, height - 80, 80, 80, SQUID_LEVEL_BLACK);

    int ramp_left = 200;
    int ramp_step = (width - 2 * ramp_left) / SQUID_LEVEL_COUNT;
    for (int level = 0; level < SQUID_LEVEL_COUNT; level++) {
        fill_rectangle(image, ramp_left + level * ramp_step, height / 2 - 60, ramp_step, 120,
                       (uint8_t)level);
    }

    size_t row_bytes = (size_t)width / 2;
    for (int row = 480; row < 600; row++) {
        for (int column = 200; column < 440; column++) {
            bool black = ((row / 2) + (column / 2)) % 2 == 0;
            squid_level_set(image + (size_t)row * row_bytes, column,
                          black ? SQUID_LEVEL_BLACK : SQUID_LEVEL_WHITE);
        }
    }
}

/* Gate test: rows 0 .. height/2 - 1 black in every column. */
static void paint_top_rows_black(uint8_t* image) {
    memset(image, 0xFF, (size_t)panel->width / 2 * panel->height);
    fill_rectangle(image, 0, 0, panel->width, panel->height / 2, SQUID_LEVEL_BLACK);
}

/* Source test: columns 0 .. width/2 - 1 black in every row. */
static void paint_left_columns_black(uint8_t* image) {
    memset(image, 0xFF, (size_t)panel->width / 2 * panel->height);
    fill_rectangle(image, 0, 0, panel->width / 2, panel->height, SQUID_LEVEL_BLACK);
}

static squid_err_t run_update(squid_engine_t* engine, squid_scan_t* scan, const uint8_t* target,
                            const char* label) {
    monitored_sink_t monitored = {.scan_sink = squid_scan_sink(scan), .label = label};
    squid_frame_sink_t sink = {.context = &monitored, .scan_frame = monitored_scan_frame};
    if (monitored.scan_sink.finish) { /* a queueing sink: pass its wait and finish through */
        sink.wait_until_pending = monitored_wait_until_pending;
        sink.finish = monitored_finish;
    }
    squid_update_request_t request = {
        .target_image = target,
        .waveform = squid_waveform_metalio(),
        .mode = SQUID_MODE_GC16,
        .temperature_celsius = 25,
        .flags = SQUID_UPDATE_DRIVE_ALL_PIXELS,
    };
    squid_update_stats_t stats = {0};
    squid_scan_stats_t scan_stats;
    int first_snapshot = status_snapshot_count;
    squid_scan_get_stats(scan, &scan_stats);
    uint32_t filler_frames_before = scan_stats.late_frames;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
    squid_scan_get_stats(scan, &scan_stats);
    printf("%s: result %d, %d frames, %.1f ms; last stream %u frames (%u filler), "
           "frame period min/avg/max %u/%u/%u us\n",
           label, result, stats.frames_scanned, (esp_timer_get_time() - start) / 1000.0,
           (unsigned)scan_stats.last_stream_frames, (unsigned)(scan_stats.late_frames - filler_frames_before),
           (unsigned)scan_stats.last_stream_shortest_frame_us,
           (unsigned)scan_stats.last_stream_average_frame_us,
           (unsigned)scan_stats.last_stream_longest_frame_us);
    /* A power fault means the panel was driven wrongly. check_power is all an
     * application needs; here the snapshots have read the chip's fault bits
     * already, which clears them, so look at those too. */
    if (result == SQUID_OK) result = power.check_power(power.context);
    if (result == SQUID_OK && snapshots_show_fault(first_snapshot)) result = SQUID_ERR_POWER;
    if (result == SQUID_ERR_POWER) printf("%s: panel power fault during the update\n", label);
    return result;
}

void app_main(void) {
    /* 0 selects the board default, which is only driven until the measurement. */
    const squid_board_t* board = &squid_board_metalio_plus;
    const squid_power_options_t power_options = {
        .vcom_millivolts = FIRST_LIGHT_VCOM_MILLIVOLTS,
        .power_on_limit_ms = POWER_ON_LIMIT_MS,
    };
    if (board->prepare(board->context) != SQUID_OK ||
        board->create_power(board->context, &power_options, &power) != SQUID_OK) {
        printf("board setup failed\n");
        return;
    }
    power_chip = power.context;
    print_temperatures();
    probe_analog_temperature_pin();

    panel = board->panel;
    squid_scan_config_t scan_config = {
        .panel = panel,
        .pins = board->pins,
        .rows_may_be_in_external_memory = true,
    };
    squid_scan_t* scan = NULL;
    if (squid_scan_create(&scan_config, &scan) != SQUID_OK) {
        printf("scan creation failed\n");
        return;
    }

    size_t image_bytes = (size_t)panel->width / 2 * panel->height;
    uint8_t* white = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM);
    uint8_t* pattern = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM);
    squid_engine_config_t engine_config = {
        .width = panel->width,
        .height = panel->height,
        .packing = board->packing,
        .use_transition_buffer = true,
        .glass_state_buffer = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM),
        /* Three frames in PSRAM, so the next frames render while one scans
         * (only one 208 KB frame fits in internal RAM). */
        .frame_buffer = heap_caps_aligned_alloc(
            16, (size_t)FIRST_LIGHT_FRAME_BUFFERS * panel->width / 4 * panel->height,
            MALLOC_CAP_SPIRAM),
        .frame_buffer_count = FIRST_LIGHT_FRAME_BUFFERS,
        .transition_buffer = heap_caps_aligned_alloc(16, (size_t)panel->width * panel->height,
                                                     MALLOC_CAP_SPIRAM),
    };
    squid_engine_t* engine = NULL;
    if (!white || !pattern || squid_engine_create(&engine_config, &engine) != SQUID_OK) {
        printf("buffer or engine creation failed\n");
        return;
    }
    squid_metalio_waveforms_init();
    memset(white, 0xFF, image_bytes);
    paint_pattern(pattern);
    squid_engine_fill_glass_state(engine, SQUID_LEVEL_BLACK);

    wait_for_go();

    int64_t power_start = esp_timer_get_time();
    squid_err_t result = SQUID_OK;
    if (FIRST_LIGHT_TEST == 2 || FIRST_LIGHT_VCOM_MILLIVOLTS == 0) {
        result = power.power_on(power.context);
        take_status_snapshot("power on (VCOM)", 0);
        if (result == SQUID_OK) result = power.set_output_enable(power.context, true);
        if (result == SQUID_OK) result = run_vcom_calibration(scan);
        if (result != SQUID_OK) {
            printf("VCOM not measured (result %d): nothing is drawn\n", result);
        }
    }
    if (FIRST_LIGHT_TEST != 2 && result == SQUID_OK) {
        power_start = esp_timer_get_time();
        result = power.power_on(power.context);
        printf("power on: result %d after %.1f ms\n", result, (esp_timer_get_time() - power_start) / 1000.0);
        take_status_snapshot("after power on", 0);
        if (result == SQUID_OK) result = power.set_output_enable(power.context, true);
        if (result == SQUID_OK) {
            take_status_snapshot("outputs enabled", 0);
            result = run_update(engine, scan, white, "clear to white");
        }
        if (result == SQUID_OK && FIRST_LIGHT_TEST == 0) {
            result = run_update(engine, scan, pattern, "alignment pattern");
        } else if (result == SQUID_OK) {
            paint_top_rows_black(pattern);
            result = run_update(engine, scan, pattern, "image 1: top rows black");
        }
    }
    power.power_off(power.context);
    if (FIRST_LIGHT_TEST == 1 && result == SQUID_OK) {
        printf("image 1 on the glass (power off); image 2 in 8 s\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(8000));
        result = power.power_on(power.context);
        take_status_snapshot("power on (image 2)", 0);
        if (result == SQUID_OK) result = power.set_output_enable(power.context, true);
        if (result == SQUID_OK) {
            paint_left_columns_black(white); /* reuse the buffer */
            result = run_update(engine, scan, white, "image 2: left columns black");
        }
        power.power_off(power.context);
    }
    printf("power off (powered %.1f ms in total); panel powered now: %s\n",
           (esp_timer_get_time() - power_start) / 1000.0,
           squid_tps65185_power_is_powered(power_chip) ? "YES" : "no");
    take_status_snapshot("after power off", 0);
    print_status_snapshots();
    printf("first light done: %s\n", result == SQUID_OK ? "ok" : "FAILED");
}
