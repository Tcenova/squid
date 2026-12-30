/*
 * SQUID tests: the display object (src/display.c) with the real engine, a
 * simulated panel in place of the scan backend, a recording power supply and
 * simulated time.
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "squid/squid_display.h"
#include "squid/squid_pixels.h"
#include "squid/squid_sim.h"
#include "test_framework.h"
#include "synthetic_waveforms.h"

#include "esp_stubs/simulated_time.h"

#define WIDTH 32
#define HEIGHT 4
#define IMAGE_BYTES (WIDTH / 2 * HEIGHT)
#define HOLD_MS 30000

/* ---- scan backend: a simulated panel ---- */

static squid_sim_panel_t sim_panel;
static bool scan_fails;
static int frames_scanned;
static int scans_open;

static squid_err_t fake_scan_frame(void* context, const uint8_t* const* rows, int row_count, int repeat_count) {
    frames_scanned += repeat_count;
    if (scan_fails) return SQUID_ERR_TIMING;
    return squid_sim_panel_scan_frame(context, rows, row_count, repeat_count);
}
squid_err_t squid_scan_create(const squid_scan_config_t* config, squid_scan_t** scan_out) {
    CHECK_EQUAL_INT(7, config->pins.pixel_clock_gpio);
    scans_open++;
    *scan_out = (squid_scan_t*)&sim_panel;
    return SQUID_OK;
}
void squid_scan_destroy(squid_scan_t* scan) {
    if (scan) scans_open--;
}
squid_frame_sink_t squid_scan_sink(squid_scan_t* scan) {
    squid_frame_sink_t sink = {.context = scan, .scan_frame = fake_scan_frame};
    return sink;
}
squid_err_t squid_scan_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count, int repeat_count) {
    return fake_scan_frame(scan, rows, row_count, repeat_count);
}
void squid_scan_get_stats(const squid_scan_t* scan, squid_scan_stats_t* stats_out) {
    (void)scan;
    memset(stats_out, 0, sizeof(*stats_out));
}
const squid_scan_timing_t* squid_scan_get_timing(const squid_scan_t* scan) {
    (void)scan;
    return NULL;
}

/* ---- power supply: records its calls, one letter each ---- */

static char calls[64];
static bool power_up_fails, vcom_fails, power_faulty, power_faults_while_measuring;
static int power_off_failures; /* the next so many fail */
static bool outputs_not_enabled, outputs_not_disabled;
static bool rails_up;
static int driven_vcom_millivolts;
static int measured_vcom_millivolts; /* 0: the measurement fails */

static void record(char call) {
    size_t length = strlen(calls);
    if (length + 1 < sizeof(calls)) calls[length] = call;
}
static bool calls_were(const char* expected) {
    bool same = strcmp(calls, expected) == 0;
    if (!same) printf("    expected calls \"%s\", got \"%s\"\n", expected, calls);
    memset(calls, 0, sizeof(calls));
    return same;
}
static squid_err_t fake_power_on(void* context) {
    (void)context;
    record('+');
    if (power_up_fails) return SQUID_ERR_POWER;
    rails_up = true;
    return SQUID_OK;
}
static squid_err_t fake_power_off(void* context) {
    (void)context;
    record('-');
    if (power_off_failures > 0) {
        power_off_failures--;
        return SQUID_ERR_IO;
    }
    rails_up = false;
    return SQUID_OK;
}
static squid_err_t fake_output_enable(void* context, bool enabled) {
    (void)context;
    record(enabled ? 'O' : 'o');
    return (enabled ? outputs_not_enabled : outputs_not_disabled) ? SQUID_ERR_IO : SQUID_OK;
}
static squid_err_t fake_check_power(void* context) {
    (void)context;
    if (power_faulty) rails_up = false;
    return power_faulty ? SQUID_ERR_POWER : SQUID_OK;
}
static squid_err_t fake_vcom_enabled(void* context, bool enabled) {
    (void)context;
    record(enabled ? 'V' : 'v');
    return vcom_fails ? SQUID_ERR_POWER : SQUID_OK;
}
static squid_err_t fake_set_vcom(void* context, int millivolts) {
    (void)context;
    driven_vcom_millivolts = millivolts;
    return SQUID_OK;
}
static squid_err_t fake_measure_vcom(void* context, squid_null_frame_scanner_t scan_null_frames,
                                     void* scanner_context, int* millivolts_out) {
    (void)context;
    record('M');
    squid_err_t result = scan_null_frames(scanner_context, 5);
    if (result != SQUID_OK || !measured_vcom_millivolts) return SQUID_ERR_MEASUREMENT;
    *millivolts_out = measured_vcom_millivolts;
    power_faulty = power_faults_while_measuring;
    return SQUID_OK;
}
static int supplies_open;
static void fake_destroy_power(void* context) {
    (void)context;
    supplies_open--;
}

/* ---- the board ---- */

static test_waveform_t gray_waveform; /* reaches every level */
static test_waveform_t fast_waveform; /* DU */
static int temperature_reads;
static int panel_celsius;
static bool temperature_fails;
static bool prepare_fails;

static squid_err_t fake_waveforms(void* context, squid_display_waveforms_t* waveforms_out) {
    CHECK(context == &gray_waveform);
    waveforms_out->full = test_waveform_get(&gray_waveform);
    waveforms_out->fast = test_waveform_get(&fast_waveform);
    return SQUID_OK;
}
static squid_err_t fake_prepare(void* context) {
    (void)context;
    record('p');
    return prepare_fails ? SQUID_ERR_IO : SQUID_OK;
}
static squid_err_t fake_temperature(void* context, int* celsius_out) {
    (void)context;
    temperature_reads++;
    *celsius_out = panel_celsius;
    return temperature_fails ? SQUID_ERR_IO : SQUID_OK;
}

static const squid_panel_timing_t test_panel = {.name = "test", .width = WIDTH, .height = HEIGHT, .bus_width_bits = 8};
static const squid_power_ops_t full_power = {
    .power_on = fake_power_on,
    .power_off = fake_power_off,
    .set_output_enable = fake_output_enable,
    .check_power = fake_check_power,
    .set_vcom_enabled = fake_vcom_enabled,
    .set_vcom_millivolts = fake_set_vcom,
    .measure_vcom = fake_measure_vcom,
    .destroy = fake_destroy_power,
};
static const squid_power_ops_t minimal_power = {
    .power_on = fake_power_on,
    .power_off = fake_power_off,
    .set_output_enable = fake_output_enable,
};
static squid_power_options_t options_received;
static squid_err_t create_full_power(void* context, const squid_power_options_t* options, squid_power_ops_t* power_out) {
    CHECK(context == &gray_waveform);
    options_received = *options;
    if (options->vcom_millivolts) driven_vcom_millivolts = options->vcom_millivolts;
    supplies_open++;
    *power_out = full_power;
    return SQUID_OK;
}
static squid_err_t create_minimal_power(void* context, const squid_power_options_t* options,
                                        squid_power_ops_t* power_out) {
    (void)context;
    if (options->vcom_millivolts) return SQUID_ERR_UNSUPPORTED;
    *power_out = minimal_power;
    return SQUID_OK;
}
static squid_err_t create_incomplete_power(void* context, const squid_power_options_t* options,
                                           squid_power_ops_t* power_out) {
    squid_err_t result = create_full_power(context, options, power_out);
    power_out->power_off = NULL;
    return result;
}
static const squid_board_t full_board = {
    .panel = &test_panel,
    .pins = {.pixel_clock_gpio = 7},
    .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
    .context = &gray_waveform,
    .create_power = create_full_power,
    .get_waveforms = fake_waveforms,
    .prepare = fake_prepare,
    .read_temperature = fake_temperature,
};

static _Alignas(16) uint8_t black_image[IMAGE_BYTES];
static _Alignas(16) uint8_t white_image[IMAGE_BYTES];

static void reset_fakes(void) {
    memset(calls, 0, sizeof(calls));
    scan_fails = power_up_fails = vcom_fails = power_faulty = rails_up = prepare_fails = false;
    power_faults_while_measuring = outputs_not_enabled = outputs_not_disabled = false;
    power_off_failures = 0;
    driven_vcom_millivolts = measured_vcom_millivolts = 0;
    frames_scanned = temperature_reads = 0;
    panel_celsius = 3;
    temperature_fails = false;
    memset(black_image, 0x00, sizeof(black_image));
    memset(white_image, 0xFF, sizeof(white_image));
    test_waveform_init(&gray_waveform, SQUID_MODE_GC16, 1, 3);
    test_waveform_init(&fast_waveform, SQUID_MODE_DU, 1, 2);
    for (int phase = 0; phase < 2; phase++) {
        test_waveform_set_toward_target(&gray_waveform, 0, phase);
        test_waveform_set_toward_target(&fast_waveform, 0, phase);
    }
}

static squid_display_t* create_display(const squid_board_t* board, uint32_t hold_ms) {
    const squid_display_config_t config = {.board = board, .power_hold_ms = hold_ms};
    squid_display_t* display = NULL;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_create(&config, &display));
    return display;
}

static squid_refresh_t refresh_done(squid_display_t* display, const uint8_t* image, squid_refresh_t refresh,
                                    squid_err_t expected) {
    squid_display_stats_t stats;
    CHECK_EQUAL_INT(expected, squid_display_update(display, image, refresh, &stats));
    return stats.refresh;
}

static bool every_net_drive_is(int pushes) {
    for (int pixel = 0; pixel < WIDTH * HEIGHT; pixel++) {
        if (sim_panel.net_drive[pixel] != pushes) return false;
    }
    return true;
}

/* ---- tests ---- */

static void test_unknown_glass_is_cleared(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    CHECK(calls_were("p")); /* created unpowered */
    CHECK_EQUAL_INT(SQUID_REFRESH_CLEAR, refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK_EQUAL_INT(SQUID_REFRESH_PARTIAL, refresh_done(display, black_image, SQUID_REFRESH_PARTIAL, SQUID_OK));
    CHECK_EQUAL_INT(1, temperature_reads);
    squid_display_destroy(display);

    /* Told what the glass shows, it drives only the changes. */
    display = create_display(&full_board, HOLD_MS);
    CHECK_EQUAL_INT(SQUID_OK, squid_display_set_glass(display, white_image));
    squid_sim_panel_reset_net_drive(&sim_panel);
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK_EQUAL_INT(0, squid_sim_panel_max_abs_net_drive(&sim_panel));
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK_EQUAL_INT(2, squid_sim_panel_max_abs_net_drive(&sim_panel));
    squid_display_destroy(display);
    CHECK_EQUAL_INT(0, scans_open);
    CHECK_EQUAL_INT(0, supplies_open);
}

static void test_power_hold(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    squid_display_set_glass(display, white_image);
    calls_were("p");
    squid_display_update(display, black_image, SQUID_REFRESH_FAST, NULL);
    CHECK(calls_were("+Oov") && rails_up); /* held, outputs and VCOM off */
    advance_time_us((HOLD_MS - 1000) * 1000LL);
    squid_display_update(display, white_image, SQUID_REFRESH_FAST, NULL);
    CHECK(calls_were("VOov")); /* no power-up */
    advance_time_us((HOLD_MS - 1000) * 1000LL);
    CHECK(rails_up);
    advance_time_us(2000 * 1000LL);
    CHECK(calls_were("-") && !rails_up);

    /* Power lost during the hold, or VCOM not coming back: a full power-up. */
    squid_display_update(display, black_image, SQUID_REFRESH_FAST, NULL);
    CHECK(calls_were("+Oov"));
    vcom_fails = true;
    squid_display_update(display, white_image, SQUID_REFRESH_FAST, NULL);
    CHECK(calls_were("V+Oov-")); /* and no hold without VCOM off */
    vcom_fails = false;

    /* A hold ends early on request. */
    squid_display_update(display, black_image, SQUID_REFRESH_FAST, NULL);
    CHECK_EQUAL_INT(SQUID_OK, squid_display_power_off(display));
    CHECK(calls_were("+Oov-"));
    squid_display_destroy(display);
}

/* The supply does not retry by itself: the display does. */
static void test_failed_power_off_is_retried(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    squid_display_set_glass(display, white_image);
    squid_display_update(display, black_image, SQUID_REFRESH_FAST, NULL);
    power_off_failures = 2;
    advance_time_us((HOLD_MS + 50) * 1000LL); /* at the end of the hold */
    CHECK(rails_up);
    advance_time_us(1000 * 1000LL);
    CHECK(!rails_up);

    scan_fails = true; /* after a failed update */
    power_off_failures = 2;
    squid_display_update(display, white_image, SQUID_REFRESH_FAST, NULL);
    CHECK(rails_up);
    advance_time_us(1000 * 1000LL);
    CHECK(!rails_up);
    scan_fails = false;

    squid_display_update(display, white_image, SQUID_REFRESH_FAST, NULL); /* on request */
    power_off_failures = 2;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_power_off(display));
    CHECK(!rails_up);
    squid_display_update(display, black_image, SQUID_REFRESH_FAST, NULL);
    power_off_failures = 1000;
    CHECK_EQUAL_INT(SQUID_ERR_POWER, squid_display_power_off(display));
    CHECK(rails_up);
    power_off_failures = 2;
    squid_display_destroy(display);
    CHECK(!rails_up && stub_timers == NULL);
}

/* What reaches the panel. Every pass pushes twice, unchanged pixels included. */
static void test_full_and_clear_drive_every_pixel(void) {
    reset_fakes();
    for (int phase = 0; phase < 2; phase++) {
        test_waveform_set(&gray_waveform, 0, phase, SQUID_LEVEL_WHITE, SQUID_LEVEL_WHITE, SQUID_DRIVE_TOWARD_WHITE);
    }
    squid_display_t* display = create_display(&full_board, 0);
    squid_display_set_glass(display, white_image);
    squid_sim_panel_reset_net_drive(&sim_panel);
    squid_display_update(display, white_image, SQUID_REFRESH_PARTIAL, NULL);
    CHECK(every_net_drive_is(0)); /* nothing changed */
    int frames_before = frames_scanned;
    squid_display_update(display, white_image, SQUID_REFRESH_FULL, NULL);
    CHECK(every_net_drive_is(2));
    int full_frames = frames_scanned - frames_before;

    squid_sim_panel_reset_net_drive(&sim_panel);
    frames_before = frames_scanned;
    squid_display_stats_t stats;
    squid_display_update(display, white_image, SQUID_REFRESH_CLEAR, &stats);
    CHECK(every_net_drive_is(4)); /* to white, then to the image */
    CHECK_EQUAL_INT(2 * full_frames, frames_scanned - frames_before);
    CHECK_EQUAL_INT(2 * full_frames, stats.update.frames_scanned);

    squid_sim_panel_reset_net_drive(&sim_panel);
    squid_display_update(display, black_image, SQUID_REFRESH_CLEAR, NULL);
    CHECK(every_net_drive_is(0)); /* to white, then to black */
    CHECK_EQUAL_INT(4 * full_frames, frames_scanned - frames_before);
    squid_display_destroy(display);
}

/* The temperature an update uses `seconds` from now. */
static int temperature_used_after(squid_display_t* display, int seconds) {
    advance_time_us(seconds * 1000000LL);
    squid_display_stats_t stats;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_update(display, white_image, SQUID_REFRESH_FAST, &stats));
    return stats.temperature_celsius;
}

static void test_failed_temperature_reading_keeps_the_last(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    squid_display_set_glass(display, white_image);
    temperature_fails = true;
    CHECK_EQUAL_INT(25, temperature_used_after(display, 0)); /* none yet: the default */
    temperature_fails = false;
    CHECK_EQUAL_INT(25, temperature_used_after(display, 4));
    CHECK_EQUAL_INT(1, temperature_reads);
    CHECK_EQUAL_INT(3, temperature_used_after(display, 2)); /* tried again after 5 s */
    CHECK_EQUAL_INT(2, temperature_reads);

    panel_celsius = 90; /* not plausible: a bus error */
    CHECK_EQUAL_INT(3, temperature_used_after(display, 59));
    CHECK_EQUAL_INT(2, temperature_reads);
    CHECK_EQUAL_INT(3, temperature_used_after(display, 2));
    CHECK_EQUAL_INT(3, temperature_reads);
    panel_celsius = -4;
    CHECK_EQUAL_INT(-4, temperature_used_after(display, 6));
    squid_display_destroy(display);
}

static void test_minimal_power_functions(void) {
    reset_fakes();
    squid_board_t board = full_board;
    board.create_power = create_minimal_power;
    board.prepare = NULL;
    board.read_temperature = NULL;
    squid_display_t* display = create_display(&board, HOLD_MS);
    CHECK_EQUAL_INT(SQUID_REFRESH_CLEAR, refresh_done(display, black_image, SQUID_REFRESH_FULL, SQUID_OK));
    CHECK(calls_were("+Oo-")); /* the rails are not held with VCOM on */
    int millivolts = 0;
    CHECK_EQUAL_INT(SQUID_ERR_UNSUPPORTED, squid_display_calibrate_vcom(display, &millivolts));
    CHECK_EQUAL_INT(SQUID_OK, squid_display_power_off(display));
    squid_display_destroy(display);
}

static void test_failures_are_repaired_next(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    squid_display_set_glass(display, white_image);
    calls_were("p");

    scan_fails = true;
    refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_ERR_SINK);
    CHECK(calls_were("+Oo-"));
    scan_fails = false;
    /* The panel was driven part of the way: only a known level helps. */
    CHECK_EQUAL_INT(SQUID_REFRESH_CLEAR, refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));

    power_faulty = true; /* seen before the update, then after it */
    refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_ERR_POWER);
    power_faulty = false;
    CHECK_EQUAL_INT(SQUID_REFRESH_CLEAR, refresh_done(display, black_image, SQUID_REFRESH_PARTIAL, SQUID_OK));

    squid_display_power_off(display);
    memset(calls, 0, sizeof(calls));
    power_up_fails = true;
    frames_scanned = 0;
    refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_ERR_POWER);
    CHECK_EQUAL_INT(0, frames_scanned);
    power_up_fails = false;
    CHECK_EQUAL_INT(SQUID_REFRESH_FULL, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));

    /* DU cannot reach a gray: refused with nothing driven, so nothing is lost. */
    memset(black_image, 0x77, sizeof(black_image));
    refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_ERR_NOT_FOUND);
    CHECK_EQUAL_INT(SQUID_REFRESH_PARTIAL, refresh_done(display, black_image, SQUID_REFRESH_PARTIAL, SQUID_OK));
    squid_display_destroy(display);
}

/* The outputs may hang on a bus that loses a write. */
static void test_outputs_that_do_not_switch(void) {
    reset_fakes();
    squid_display_t* display = create_display(&full_board, HOLD_MS);
    squid_display_set_glass(display, white_image);
    calls_were("p");

    /* Not enabled: nothing is scanned, and nothing counts as shown. */
    outputs_not_enabled = true;
    refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_ERR_IO);
    CHECK(calls_were("+O-") && !rails_up);
    CHECK_EQUAL_INT(0, frames_scanned);
    int millivolts = 0;
    measured_vcom_millivolts = 2100;
    CHECK_EQUAL_INT(SQUID_ERR_IO, squid_display_calibrate_vcom(display, &millivolts));
    CHECK(calls_were("+O-"));
    outputs_not_enabled = false;
    CHECK_EQUAL_INT(SQUID_REFRESH_FULL, refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK(calls_were("+Oov"));

    /* Not disabled: the image is shown, but the rails are not held. */
    outputs_not_disabled = true;
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));
    CHECK(calls_were("VOo-") && !rails_up);
    outputs_not_disabled = false;
    CHECK_EQUAL_INT(SQUID_REFRESH_FAST, refresh_done(display, black_image, SQUID_REFRESH_FAST, SQUID_OK));
    squid_display_destroy(display);
}

static void test_vcom_calibration(void) {
    reset_fakes();
    const squid_display_config_t config = {.board = &full_board, .vcom_millivolts = 1900, .power_hold_ms = HOLD_MS};
    squid_display_t* display = NULL;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_create(&config, &display));
    CHECK_EQUAL_INT(1900, driven_vcom_millivolts);
    CHECK(options_received.power_on_limit_ms > HOLD_MS);
    squid_display_set_glass(display, white_image);
    calls_were("p");

    int millivolts = -1;
    CHECK_EQUAL_INT(SQUID_ERR_MEASUREMENT, squid_display_calibrate_vcom(display, &millivolts));
    CHECK_EQUAL_INT(-1, millivolts);
    CHECK_EQUAL_INT(1900, driven_vcom_millivolts);
    CHECK(calls_were("+OMo-"));

    measured_vcom_millivolts = 2100;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_calibrate_vcom(display, &millivolts));
    CHECK_EQUAL_INT(2100, millivolts);
    CHECK_EQUAL_INT(2100, driven_vcom_millivolts);
    CHECK(calls_were("+OMov"));

    /* A power fault meanwhile: the reading is not used. */
    power_faults_while_measuring = true;
    measured_vcom_millivolts = 2300;
    CHECK_EQUAL_INT(SQUID_ERR_POWER, squid_display_calibrate_vcom(display, &millivolts));
    CHECK_EQUAL_INT(2100, millivolts);
    CHECK_EQUAL_INT(2100, driven_vcom_millivolts);
    CHECK(!rails_up);
    power_faulty = false;
    CHECK_EQUAL_INT(SQUID_REFRESH_CLEAR, refresh_done(display, white_image, SQUID_REFRESH_FAST, SQUID_OK));
    squid_display_destroy(display);
}

static void test_invalid_boards(void) {
    reset_fakes();
    squid_display_t* display = NULL;
    squid_board_t board = full_board;
    squid_display_config_t config = {.board = &board};
    board.create_power = NULL;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_display_create(&config, &display));
    board.create_power = create_incomplete_power;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_display_create(&config, &display));
    CHECK_EQUAL_INT(0, supplies_open);
    board.create_power = create_minimal_power;
    config.vcom_millivolts = 1900; /* this supply cannot set it */
    CHECK_EQUAL_INT(SQUID_ERR_UNSUPPORTED, squid_display_create(&config, &display));
    board = full_board;
    board.get_waveforms = NULL;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_display_create(&config, &display));
    board = full_board;
    squid_panel_timing_t narrow_panel = test_panel;
    narrow_panel.width = 48; /* not a multiple of 32 */
    board.panel = &narrow_panel;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_display_create(&config, &display));

    board = full_board;
    config.vcom_millivolts = 0;
    config.power_hold_ms = UINT32_MAX;
    CHECK_EQUAL_INT(SQUID_OK, squid_display_create(&config, &display));
    CHECK(options_received.power_on_limit_ms == UINT32_MAX);
    squid_display_destroy(display);
    display = NULL;

    prepare_fails = true;
    CHECK_EQUAL_INT(SQUID_ERR_IO, squid_display_create(&config, &display));
    CHECK(display == NULL);
    CHECK_EQUAL_INT(0, scans_open);
    squid_display_destroy(NULL);
}

int main(void) {
    printf("test_display\n");
    squid_sim_panel_init(&sim_panel, WIDTH, HEIGHT, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    RUN_TEST(test_unknown_glass_is_cleared);
    RUN_TEST(test_power_hold);
    RUN_TEST(test_failed_power_off_is_retried);
    RUN_TEST(test_full_and_clear_drive_every_pixel);
    RUN_TEST(test_failed_temperature_reading_keeps_the_last);
    RUN_TEST(test_minimal_power_functions);
    RUN_TEST(test_failures_are_repaired_next);
    RUN_TEST(test_outputs_that_do_not_switch);
    RUN_TEST(test_vcom_calibration);
    RUN_TEST(test_invalid_boards);
    squid_sim_panel_free(&sim_panel);
    return test_summary();
}
