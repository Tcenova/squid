/*
 * Scan backend bring-up on the Metalio E-Ink4-Plus, with the panel power OFF.
 *
 * The panel's high voltage rails are never switched on: the power chip is
 * only woken into standby to read its revision, and XOE/MODE stay low.
 * Scanning an unpowered panel does nothing to it. What this checks:
 *
 *   1. board: port expander and power chip answer (standby only)
 *   2. scan: the hardware sends exactly the expected number of lines, data
 *      lines and frames, for 1 and several repeats (on-chip edge counters)
 *   3. CKV: one pulse per line, at the programmed place (on-chip capture)
 *   4. whole engine updates through the real scan, with the frame buffer in
 *      internal RAM and in PSRAM
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

/* 1: start frames as freeink does (squid_scan_config_t.gate_start_while_clock_high). */
#ifndef SCAN_LATCH_OFFSET_CLOCKS
#define SCAN_LATCH_OFFSET_CLOCKS 0 /* 0: derived from the SPV limits */
#endif
#ifndef SCAN_FREEINK_FRAME_START
#define SCAN_FREEINK_FRAME_START 0
#endif

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "squid/boards/squid_board_metalio_plus.h"
#include "squid/squid_engine.h"
#include "squid/squid_pixels.h"
#include "squid/squid_scan.h"
#include "squid_metalio_tables.h"
#include "signal_monitor.h"

#define MAIN_TASK_PRIORITY 5

static squid_scan_t* scan;
static const squid_panel_timing_t* panel;
static int failures;

static void check(bool condition, const char* description) {
    printf("  [%s] %s\n", condition ? "ok" : "FAIL", description);
    if (!condition) failures++;
}

/* ---- rows ---- */

static uint8_t* hold_rows_memory;
static const uint8_t** hold_rows;

/* Every row points at one all-hold row: what an idle frame sends. */
static bool create_hold_frame(void) {
    size_t row_bytes = panel->width / 4u;
    hold_rows_memory = heap_caps_aligned_calloc(16, 1, row_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    hold_rows = heap_caps_calloc(panel->height, sizeof(*hold_rows), MALLOC_CAP_INTERNAL);
    if (!hold_rows_memory || !hold_rows) return false;
    for (int row = 0; row < panel->height; row++) hold_rows[row] = hold_rows_memory;
    return true;
}

/* ---- 2. line and frame counts ---- */

static void check_counts(int repeat_count) {
    const squid_scan_timing_t* timing = squid_scan_get_timing(scan);
    int data_lines = panel->lead_in_lines - 1 + panel->height + panel->trailing_lines - 1;
    signal_monitor_clear_counts();
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_scan_frame(scan, hold_rows, panel->height, repeat_count);
    int64_t elapsed_us = esp_timer_get_time() - start;
    edge_counts_t counts;
    signal_monitor_read_counts(&counts);

    printf("\n%d frame(s): result %d, %lld us (nominal %u us)\n", repeat_count, result,
           (long long)elapsed_us, (unsigned)(timing->frame_us * (uint32_t)repeat_count));
    int expected[SIGNAL_COUNT] = {
        [SIGNAL_PIXEL_CLOCK] = (int)(timing->line_clocks * timing->frame_lines) * repeat_count,
        [SIGNAL_LATCH_ENABLE] = (int)timing->frame_lines * repeat_count,
        [SIGNAL_START_LINE] = data_lines * repeat_count,
        [SIGNAL_GATE_START] = repeat_count,
        [SIGNAL_GATE_CLOCK] = (int)timing->frame_lines * repeat_count,
    };
    for (int signal = 0; signal < SIGNAL_COUNT; signal++) {
        if (!counts.counted[signal]) {
            printf("  %-5s not counted\n", monitored_signal_names[signal]);
            continue;
        }
        printf("  %-5s %8d edges, expected %8d\n", monitored_signal_names[signal],
               counts.edges[signal], expected[signal]);
    }
    check(result == SQUID_OK, "scan finished");
    check(counts.edges[SIGNAL_LATCH_ENABLE] == expected[SIGNAL_LATCH_ENABLE], "XLE: one per line");
    check(counts.edges[SIGNAL_START_LINE] == expected[SIGNAL_START_LINE], "XSTL: one per data line");
    check(counts.edges[SIGNAL_GATE_START] == expected[SIGNAL_GATE_START], "SPV: one per frame");
    check(counts.edges[SIGNAL_GATE_CLOCK] == expected[SIGNAL_GATE_CLOCK], "CKV: one per line");
}

/* ---- 2b. the stream: frames queued one by one, with a CPU delay ---- */

/*
 * Queues `call_count` single frames, spending `delay_us` of CPU between
 * queue calls (standing in for rendering), then finishes. The stream starts
 * once the queue is full, so while frames come at least as fast as they are
 * scanned, every frame follows the one before with no gap and no filler;
 * slower, the queue runs dry and all-hold filler frames fill the gaps. Checked three ways: SPV pulses counted at the
 * pin, the elapsed time against frames * frame_us, and the frame-end
 * interrupt intervals.
 */
static void check_stream(int call_count, uint32_t delay_us) {
    const squid_scan_timing_t* timing = squid_scan_get_timing(scan);
    squid_scan_stats_t before;
    squid_scan_get_stats(scan, &before);
    signal_monitor_clear_counts();
    int64_t start = esp_timer_get_time();
    squid_err_t result = SQUID_OK;
    for (int call = 0; call < call_count && result == SQUID_OK; call++) {
        result = squid_scan_queue_frame(scan, hold_rows, panel->height, 1);
        int64_t busy_until = esp_timer_get_time() + delay_us;
        while (esp_timer_get_time() < busy_until) {
        }
    }
    if (result == SQUID_OK) result = squid_scan_finish(scan);
    int64_t elapsed_us = esp_timer_get_time() - start;
    edge_counts_t counts;
    signal_monitor_read_counts(&counts);
    squid_scan_stats_t after;
    squid_scan_get_stats(scan, &after);
    uint32_t late = after.late_frames - before.late_frames;
    uint32_t missed = after.missed_decisions - before.missed_decisions;
    int frames = (int)after.last_stream_frames;

    printf("\nstream of %d frames, %u us apart: result %d, %d frames scanned (%u filler), "
           "%u missed decisions\n",
           call_count, (unsigned)delay_us, result, frames, (unsigned)late, (unsigned)missed);
    printf("  SPV pulses %d; %lld us elapsed = %.3f frames of %u us; frame ends %u..%u us apart\n",
           counts.edges[SIGNAL_GATE_START], (long long)elapsed_us,
           (double)elapsed_us / timing->frame_us, (unsigned)timing->frame_us,
           (unsigned)after.last_stream_shortest_frame_us,
           (unsigned)after.last_stream_longest_frame_us);
    /* No filler while frames come at frame rate; certainly fillers at half
     * of it (the queue's head start covers a few frames). In between the
     * count depends on the head start, so it is only reported. */
    bool expect_no_filler = delay_us <= timing->frame_us;
    bool expect_filler = delay_us >= 2 * timing->frame_us;
    check(result == SQUID_OK, "stream finished");
    check(missed == 0, "every frame's successor chosen in time");
    check(frames == call_count + (int)late, "frames = queued + filler");
    check(counts.edges[SIGNAL_GATE_START] == frames, "SPV: one per frame");
    if (expect_no_filler) check(late == 0, "no filler frames");
    if (expect_filler) check(late > 0, "filler frames when late");
    check(after.last_stream_longest_frame_us < timing->frame_us + 100 &&
              after.last_stream_shortest_frame_us + 100 > timing->frame_us,
          "frame period within 100 us of frame_us");
}

/* ---- 3. CKV placement ---- */

static void check_gate_clock_timing(void) {
    const squid_scan_timing_t* timing = squid_scan_get_timing(scan);
    gate_timing_report_t report;
    signal_monitor_capture_begin();
    squid_scan_frame(scan, hold_rows, panel->height, 1);
    signal_monitor_capture_end(&report);

    printf("\nCKV placement over %d lines (capture at %u Hz):\n", report.lines_measured,
           (unsigned)report.capture_resolution_hz);
    printf("  line period      %u..%u ns (expected %u)\n", (unsigned)report.line_period_min_ns,
           (unsigned)report.line_period_max_ns, (unsigned)timing->line_ns);
    printf("  CKV rise after XLE   %u..%u ns\n", (unsigned)report.gate_rise_after_latch_min_ns,
           (unsigned)report.gate_rise_after_latch_max_ns);
    printf("  CKV fall before XLE  %u..%u ns\n", (unsigned)report.gate_fall_before_latch_min_ns,
           (unsigned)report.gate_fall_before_latch_max_ns);
    printf("  (expected: low %u ns in total, high %u ns)\n", (unsigned)timing->gate_clock_low_ns,
           (unsigned)timing->gate_clock_high_ns);
    check(report.lines_measured > 100, "captured enough lines");
    check(report.lines_with_one_gate_pulse == report.lines_measured, "one CKV pulse in every line");
    uint32_t one_capture_tick_ns = 1000000000u / report.capture_resolution_hz + 1;
    check(report.line_period_max_ns - report.line_period_min_ns <= 2 * one_capture_tick_ns,
          "line period steady");
    check(report.gate_rise_after_latch_max_ns - report.gate_rise_after_latch_min_ns <=
              2 * one_capture_tick_ns,
          "CKV rise steady within the line");
}

static void scan_one_hold_frame(void) { squid_scan_frame(scan, hold_rows, panel->height, 1); }

/* The start of a frame, edge by edge, in three views sharing CKV rises. */
static void print_frame_start_timelines(const squid_scan_pins_t* pins, void (*run)(void)) {
    const timeline_signal_t gate_view[3] = {
        {pins->gate_clock_gpio, true, "CKV"},
        {pins->gate_start_gpio, false, "SPV"},
        {pins->gate_start_gpio, true, "SPV"},
    };
    const timeline_signal_t latch_view[3] = {
        {pins->gate_clock_gpio, true, "CKV"},
        {pins->gate_clock_gpio, false, "CKV"},
        {pins->latch_enable_gpio, true, "XLE"},
    };
    const timeline_signal_t source_view[3] = {
        {pins->latch_enable_gpio, true, "XLE"},
        {pins->latch_enable_gpio, false, "XLE"},
        {pins->start_line_gpio, false, "XSTL"},
    };
    printf("\nframe start, gate view:\n");
    signal_monitor_print_timeline(gate_view, run);
    printf("frame start, latch view:\n");
    signal_monitor_print_timeline(latch_view, run);
    const timeline_signal_t spv_low_pulse_view[3] = {
        {pins->gate_start_gpio, false, "SPV"},
        {pins->gate_start_gpio, true, "SPV"},
        {pins->gate_clock_gpio, false, "CKV"},
    };
    printf("frame start, SPV with CKV falls:\n");
    signal_monitor_print_timeline(spv_low_pulse_view, run);
    const timeline_signal_t start_view[3] = {
        {pins->gate_start_gpio, false, "SPV"},
        {pins->latch_enable_gpio, true, "XLE"},
        {pins->start_line_gpio, false, "XSTL"},
    };
    printf("frame start, SPV/XLE/XSTL view:\n");
    signal_monitor_print_timeline(start_view, run);
    printf("frame start, source view:\n");
    signal_monitor_print_timeline(source_view, run);
}

/* ---- 3b. data lines ---- */

static volatile bool background_scan_done;

static void background_scan_task(void* rows) {
    squid_scan_frame(scan, rows, panel->height, 34);
    background_scan_done = true;
    vTaskDelete(NULL);
}

/*
 * Scans frames whose every row holds `byte_value` while this core samples
 * D0..D7 straight from the pins. A set bit should read high for the data
 * window's share of each line (304 of 340 clocks, ~89 %), a clear bit never.
 */
static void check_data_lines(const squid_scan_pins_t* pins, uint8_t byte_value) {
    size_t row_bytes = panel->width / 4u;
    uint8_t* row = heap_caps_aligned_alloc(16, row_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    const uint8_t** rows = heap_caps_calloc(panel->height, sizeof(*rows), MALLOC_CAP_INTERNAL);
    if (!row || !rows) return;
    memset(row, byte_value, row_bytes);
    for (int index = 0; index < panel->height; index++) rows[index] = row;
    for (int bit = 0; bit < 8; bit++) gpio_input_enable((gpio_num_t)pins->data_gpios[bit]);

    /* Samples only while the scan runs: data is out for 304 of 340 clocks of
     * a line, so a set bit reads high about 89% of the time. */
    int high_samples[8] = {0};
    const int sample_limit = 200000;
    int sample_count = 0;
    background_scan_done = false;
    xTaskCreatePinnedToCore(background_scan_task, "scan", 4096, rows, MAIN_TASK_PRIORITY, NULL,
                            1 - xPortGetCoreID());
    vTaskDelay(pdMS_TO_TICKS(30));
    while (sample_count < sample_limit && !background_scan_done) {
        sample_count++;
        for (int bit = 0; bit < 8; bit++) {
            high_samples[bit] += gpio_get_level((gpio_num_t)pins->data_gpios[bit]);
        }
    }
    while (!background_scan_done) vTaskDelay(1);
    if (sample_count == 0) sample_count = 1;

    printf("\nrows of 0x%02X: share of samples high, D0..D7:", byte_value);
    bool all_match = sample_count > 1000;
    for (int bit = 0; bit < 8; bit++) {
        int percent = high_samples[bit] * 100 / sample_count;
        printf(" %d%%", percent);
        bool expected_high = (byte_value >> bit) & 1;
        if (expected_high ? (percent < 80 || percent > 95) : percent != 0) all_match = false;
    }
    printf(" (%d samples)\n", sample_count);
    check(all_match, "data lines carry the row bytes");
    heap_caps_free(row);
    heap_caps_free(rows);
}

/* ---- 4b. what the engine sends ---- */

typedef struct {
    int frames;
    long long code_counts[4]; /* hold, toward black, toward white, 3 */
    int rows_shared;          /* rows pointing at the same address as the row before */
    long long pin_samples;    /* D0..D7 sampled at the pins while the frames scan */
    long long pin_high_samples[8];
} code_census_t;

/* A scan run on the other core, so this one can sample the pins meanwhile. */
typedef struct {
    const uint8_t* const* rows;
    int row_count;
    int repeat_count;
    volatile bool done;
    squid_err_t result;
} pinned_scan_t;

static void pinned_scan_task(void* context) {
    pinned_scan_t* pinned = context;
    pinned->result = squid_scan_frame(scan, pinned->rows, pinned->row_count, pinned->repeat_count);
    pinned->done = true;
    vTaskDelete(NULL);
}

static squid_err_t census_scan(void* context, const uint8_t* const* rows, int row_count,
                             int repeat_count) {
    code_census_t* census = context;
    size_t row_bytes = panel->width / 4u;
    census->frames += repeat_count;
    for (int row = 0; row < row_count; row++) {
        if (row > 0 && rows[row] == rows[row - 1]) census->rows_shared++;
        for (size_t byte_index = 0; byte_index < row_bytes; byte_index++) {
            uint8_t byte = rows[row][byte_index];
            for (int shift = 0; shift < 8; shift += 2) {
                census->code_counts[(byte >> shift) & 3] += repeat_count;
            }
        }
    }
    /* What actually leaves the DMA: sample the data pins during the scan. */
    pinned_scan_t pinned = {.rows = rows, .row_count = row_count, .repeat_count = repeat_count};
    squid_scan_pins_t board_pins = squid_metalio_plus_scan_pins();
    const squid_scan_pins_t* pins = &board_pins;
    xTaskCreatePinnedToCore(pinned_scan_task, "scan", 4096, &pinned, MAIN_TASK_PRIORITY, NULL,
                            1 - xPortGetCoreID());
    while (!pinned.done) {
        census->pin_samples++;
        for (int bit = 0; bit < 8; bit++) {
            census->pin_high_samples[bit] += gpio_get_level((gpio_num_t)pins->data_gpios[bit]);
        }
    }
    return pinned.result;
}

/* The same updates as examples/first_light, with the codes counted. */
static void census_first_light_updates(void) {
    size_t image_bytes = (size_t)panel->width / 2 * panel->height;
    uint8_t* white = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM);
    squid_engine_config_t config = {
        .width = panel->width,
        .height = panel->height,
        .packing = SQUID_METALIO_PLUS_PACKING,
        .use_transition_buffer = true,
        .glass_state_buffer = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM),
        .frame_buffer = heap_caps_aligned_alloc(16, (size_t)panel->width / 4 * panel->height,
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
        .transition_buffer = heap_caps_aligned_alloc(16, (size_t)panel->width * panel->height,
                                                     MALLOC_CAP_SPIRAM),
    };
    squid_engine_t* engine = NULL;
    if (!white || squid_engine_create(&config, &engine) != SQUID_OK) return;
    memset(white, 0xFF, image_bytes);
    squid_engine_fill_glass_state(engine, SQUID_LEVEL_BLACK);
    code_census_t census = {0};
    squid_frame_sink_t sink = {.context = &census, .scan_frame = census_scan};
    squid_update_request_t request = {
        .target_image = white,
        .waveform = squid_waveform_metalio(),
        .mode = SQUID_MODE_GC16,
        .temperature_celsius = 25,
        .flags = SQUID_UPDATE_DRIVE_ALL_PIXELS,
    };
    squid_update_stats_t stats;
    squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
    long long total = census.code_counts[0] + census.code_counts[1] + census.code_counts[2] +
                      census.code_counts[3];
    printf("\nGC16 black -> white, all pixels: result %d, %d frames; codes sent: "
           "hold %lld, black %lld, white %lld, 3: %lld (of %lld); shared rows %d\n",
           result, census.frames, census.code_counts[0], census.code_counts[1],
           census.code_counts[2], census.code_counts[3], total, census.rows_shared);
    check(census.code_counts[2] > total / 2, "black -> white sends mostly toward-white codes");
    /*
     * Toward-white codes are 0b10, so the odd data bits are high exactly
     * while a 0xAA byte is on the bus: the share of white codes sent, times
     * the share of each line that carries data, times the share of lines
     * that are panel rows. The even bits never go high.
     */
    const squid_scan_timing_t* timing = squid_scan_get_timing(scan);
    double white_share = total ? (double)census.code_counts[2] / (double)total : 0.0;
    double expected_percent = 100.0 * white_share * timing->data_clocks / timing->line_clocks *
                              panel->height / timing->frame_lines;
    printf("D0..D7 at the pins during those scans (odd bits expected %.1f%%, even 0%%):",
           expected_percent);
    bool pins_match = census.pin_samples > 1000;
    for (int bit = 0; bit < 8; bit++) {
        int percent = (int)(census.pin_high_samples[bit] * 100 / (census.pin_samples ? census.pin_samples : 1));
        printf(" %d%%", percent);
        bool bit_matches = (bit & 1) ? percent > expected_percent - 5 && percent < expected_percent + 5
                                     : percent == 0;
        if (!bit_matches) pins_match = false;
    }
    printf(" (%lld samples)\n", census.pin_samples);
    check(pins_match, "the engine's frames reach the pins");
    squid_engine_destroy(engine);
    heap_caps_free(white);
    heap_caps_free(config.glass_state_buffer);
    heap_caps_free(config.frame_buffer);
    heap_caps_free(config.transition_buffer);
}

/* ---- 4. whole updates ---- */

typedef struct {
    int64_t time_in_scan_us; /* time spent inside scan calls (waiting for the hardware) */
    int scan_calls;
} timed_sink_t;

static squid_err_t timed_scan(void* context, const uint8_t* const* rows, int row_count,
                            int repeat_count) {
    timed_sink_t* timed = context;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_scan_frame(scan, rows, row_count, repeat_count);
    timed->time_in_scan_us += esp_timer_get_time() - start;
    timed->scan_calls++;
    return result;
}

static squid_err_t timed_queue(void* context, const uint8_t* const* rows, int row_count,
                             int repeat_count) {
    timed_sink_t* timed = context;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_scan_queue_frame(scan, rows, row_count, repeat_count);
    timed->time_in_scan_us += esp_timer_get_time() - start;
    timed->scan_calls++;
    return result;
}

static squid_err_t timed_wait(void* context, int pending_calls_allowed) {
    timed_sink_t* timed = context;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_scan_wait_until_pending(scan, pending_calls_allowed);
    timed->time_in_scan_us += esp_timer_get_time() - start;
    return result;
}

static squid_err_t timed_finish(void* context) {
    timed_sink_t* timed = context;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_scan_finish(scan);
    timed->time_in_scan_us += esp_timer_get_time() - start;
    return result;
}

static uint32_t random_state = 88172645u;
static uint32_t next_random(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

/* frame_buffer_count 0: one buffer and a synchronous sink (each call waits
 * for its frames); otherwise the queueing sink with that many buffers. */
static void run_update(const char* label, uint32_t frame_memory, int mode, unsigned flags,
                       bool random_images, int frame_buffer_count) {
    size_t image_bytes = (size_t)panel->width / 2 * panel->height;
    size_t frame_bytes = (size_t)panel->width / 4 * panel->height;
    size_t transition_bytes = (size_t)panel->width * panel->height;
    uint8_t* target = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM);
    uint8_t* glass = heap_caps_aligned_alloc(16, image_bytes, MALLOC_CAP_SPIRAM);
    uint8_t* transitions = heap_caps_aligned_alloc(16, transition_bytes, MALLOC_CAP_SPIRAM);
    int buffers = frame_buffer_count ? frame_buffer_count : 1;
    uint8_t* frame = heap_caps_aligned_alloc(16, frame_bytes * (size_t)buffers,
                                             frame_memory | MALLOC_CAP_DMA);
    if (!target || !glass || !transitions || !frame) {
        printf("%-40s allocation failed\n", label);
        goto done;
    }
    for (size_t byte_index = 0; byte_index < image_bytes; byte_index++) {
        target[byte_index] = random_images ? (uint8_t)next_random() : 0x00;
        glass[byte_index] = random_images ? (uint8_t)next_random() : 0xFF;
    }
    squid_engine_config_t config = {
        .width = panel->width,
        .height = panel->height,
        .packing = SQUID_METALIO_PLUS_PACKING,
        .use_transition_buffer = true,
        .glass_state_buffer = glass,
        .frame_buffer = frame,
        .frame_buffer_count = buffers,
        .transition_buffer = transitions,
    };
    squid_engine_t* engine = NULL;
    if (squid_engine_create(&config, &engine) != SQUID_OK) {
        printf("%-40s engine creation failed\n", label);
        goto done;
    }
    timed_sink_t timed = {0};
    squid_frame_sink_t sink = {.context = &timed, .scan_frame = timed_scan};
    if (frame_buffer_count) {
        sink = (squid_frame_sink_t){.context = &timed,
                                  .scan_frame = timed_queue,
                                  .wait_until_pending = timed_wait,
                                  .finish = timed_finish};
    }
    squid_scan_stats_t scan_before;
    squid_scan_get_stats(scan, &scan_before);
    squid_update_request_t request = {
        .target_image = target,
        .waveform = squid_waveform_metalio(),
        .mode = mode,
        .temperature_celsius = 25,
        .flags = flags,
    };
    squid_update_stats_t stats;
    int64_t start = esp_timer_get_time();
    squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
    int64_t total_us = esp_timer_get_time() - start;
    squid_engine_destroy(engine);
    squid_scan_stats_t scan_after;
    squid_scan_get_stats(scan, &scan_after);
    uint32_t frames_sent = scan_after.frames_scanned - scan_before.frames_scanned;
    uint32_t late = scan_after.late_frames - scan_before.late_frames;
    double frame_ms = squid_scan_get_timing(scan)->frame_us / 1000.0;
    printf("%-44s result %d: %3d frames in %2d calls, %3u sent (%u filler) | total %6.1f ms "
           "= %5.2f frame periods | waiting %6.1f, CPU %5.1f\n",
           label, result, stats.frames_scanned, timed.scan_calls, (unsigned)frames_sent,
           (unsigned)late, total_us / 1000.0, total_us / 1000.0 / frame_ms,
           timed.time_in_scan_us / 1000.0, (total_us - timed.time_in_scan_us) / 1000.0);
    if (frame_buffer_count) {
        printf("%-44s frame ends %u..%u us apart, %u missed decisions, %u late decisions\n", "",
               (unsigned)scan_after.last_stream_shortest_frame_us,
               (unsigned)scan_after.last_stream_longest_frame_us,
               (unsigned)(scan_after.missed_decisions - scan_before.missed_decisions),
               (unsigned)(scan_after.late_decisions - scan_before.late_decisions));
    }
    check(result == SQUID_OK, "update completed");
done:
    heap_caps_free(target);
    heap_caps_free(glass);
    heap_caps_free(transitions);
    heap_caps_free(frame);
}

/* ---- main ---- */

void app_main(void) {
    vTaskPrioritySet(NULL, MAIN_TASK_PRIORITY);
    printf("\nsquid scan bring-up, panel power OFF\n");

    /* 1. board */
    squid_metalio_plus_config_t board_config = {0};
    squid_metalio_plus_t* board = NULL;
    squid_err_t result = squid_metalio_plus_create(&board_config, &board);
    check(result == SQUID_OK, "board created (expander answers, power chip off)");
    if (result == SQUID_OK) {
        uint8_t revision = 0;
        int celsius = 0;
        result = squid_metalio_plus_probe_power_chip(board, &revision, &celsius);
        printf("  power chip: result %d, revision 0x%02X, thermistor %d C\n", result, revision,
               celsius);
        check(result == SQUID_OK, "power chip answers in standby");
        check(!squid_metalio_plus_is_powered(board), "panel power is off");
    }

    /* 2-3. scan */
    panel = squid_metalio_plus_panel();
    squid_scan_config_t scan_config = {
        .panel = panel,
        .pins = squid_metalio_plus_scan_pins(),
        .rows_may_be_in_external_memory = true,
        /* freeink's frame start (CKV high while SPV is low); see squid_scan.h */
        .gate_start_while_clock_high = SCAN_FREEINK_FRAME_START,
        .latch_offset_clocks = SCAN_LATCH_OFFSET_CLOCKS,
    };
    result = squid_scan_create(&scan_config, &scan);
    check(result == SQUID_OK, "scan backend created");
    if (result != SQUID_OK || !create_hold_frame()) {
        printf("cannot continue\n");
        return;
    }
    const squid_scan_timing_t* timing = squid_scan_get_timing(scan);
    printf("timing: %u Hz XCL, %u clocks/line = %u ns, CKV %u ns high / %u ns low, %u lines, %u us/frame\n",
           (unsigned)timing->pixel_clock_hz, (unsigned)timing->line_clocks,
           (unsigned)timing->line_ns, (unsigned)timing->gate_clock_high_ns,
           (unsigned)timing->gate_clock_low_ns, (unsigned)timing->frame_lines,
           (unsigned)timing->frame_us);
    signal_monitor_create(&scan_config.pins);

    check_counts(1);
    check_counts(2);
    check_counts(5);
    check_counts(17);
    check_stream(10, 0);
    check_stream(10, 5000);
    check_stream(10, 8000);
    check_stream(10, 10000);
    check_stream(10, 13000);
    check_stream(6, 25000);
    check_gate_clock_timing();
    print_frame_start_timelines(&scan_config.pins, scan_one_hold_frame);
    check_data_lines(&scan_config.pins, 0xFF);
    check_data_lines(&scan_config.pins, 0x00);
    check_data_lines(&scan_config.pins, 0x0F);
    check_data_lines(&scan_config.pins, 0xA5);


    /* 5. updates */
    squid_metalio_waveforms_init();
    census_first_light_updates();
    printf("\nwhole updates through the scan (panel power off):\n");
    printf("largest free block: internal %u, PSRAM %u bytes\n",
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    run_update("GC16 random, internal, synchronous", MALLOC_CAP_INTERNAL, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 0);
    run_update("GC16 random, PSRAM, synchronous", MALLOC_CAP_SPIRAM, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 0);
    run_update("GC16 random, internal, stream, 1 buffer", MALLOC_CAP_INTERNAL, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 1);
    run_update("GC16 random, internal, stream, 2 buffers", MALLOC_CAP_INTERNAL, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 2);
    run_update("GC16 random, PSRAM, stream, 2 buffers", MALLOC_CAP_SPIRAM, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 2);
    run_update("GC16 random, PSRAM, stream, 3 buffers", MALLOC_CAP_SPIRAM, SQUID_MODE_GC16,
               SQUID_UPDATE_DRIVE_ALL_PIXELS, true, 3);
    run_update("DU white -> black, PSRAM, stream, 3", MALLOC_CAP_SPIRAM, SQUID_MODE_DU, 0,
               false, 3);

    squid_scan_stats_t stats;
    squid_scan_get_stats(scan, &stats);
    printf("\nscan stats: %u queued, %u streams, %u frames, %u filler, %u missed decisions, "
           "%u late decisions, %u underruns, %u timeouts, last prepare %u us\n",
           (unsigned)stats.scans, (unsigned)stats.streams, (unsigned)stats.frames_scanned,
           (unsigned)stats.late_frames, (unsigned)stats.missed_decisions,
           (unsigned)stats.late_decisions, (unsigned)stats.underruns, (unsigned)stats.timeouts,
           (unsigned)stats.last_prepare_us);
    check(stats.missed_decisions == 0, "no missed decisions");
    check(stats.late_decisions == 0, "no late decisions");
    check(stats.underruns == 0, "no FIFO underruns");
    printf("\nbring-up done: %d failure(s)\n", failures);
}
