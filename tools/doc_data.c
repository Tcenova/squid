/*
 * doc_data: writes the data behind the documentation figures as JSON, from
 * squid's own code, so the figures show what the code does.
 *
 *   line     where XLE, CKV and the data window sit in one line: from
 *            squid_timing_derive() for the example panel, with the ESP32-S31
 *            scan backend's placement of XLE and CKV
 *   frame    the lines of one frame, the DMA list items that feed them and
 *            the stream's decision point
 *   updates  example updates run on the real engine, frame by frame: the
 *            drive code each kind of pixel change gets in every scanned
 *            frame, and which frames the CPU rendered
 *
 * tools/doc_figures.py draws the figures from this file. Usage:
 *   doc_data docs/figures/figure_data.json
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "squid/squid_engine.h"
#include "squid/squid_pixels.h"
#include "squid/squid_timing.h"
#include "squid/squid_types.h"
#include "squid/squid_waveform.h"
#include "squid_metalio_tables.h"

/* ------------------------------------------------------------------------- */
/* Scan backend placement, copied from src/esp/scan_lcd.c (ESP-only code).    */
/* Keep in step with place_latch_in_line() and configure_lcd_timing().        */
/* ------------------------------------------------------------------------- */

#define PERIPHERAL_CLOCK_HZ 160000000u   /* ESP32-S31 LCD_CAM clock */
#define GATE_CLOCK_TIMER_HZ 80000000u    /* MCPWM timer resolution */
#define GATE_CLOCK_SYNC_LATENCY_TICKS 4u /* XLE edge to timer reset */
#define GATE_CLOCK_FALL_TICKS 1u         /* earliest fall after the reset */
#define SPV_SETUP_MARGIN_NS 400u         /* wanted SPV setup before CKV falls */
#define LATCH_TO_DATA_EXTRA_CLOCKS 1u    /* keeps XLE end to data above 200 ns */
#define DECISION_POINT_PERCENT_OF_ROWS 75
#define HOLD_BLOCK_MAX_ROWS 8
#define DMA_ITEM_MAX_BYTES 4032

/* Writes the line layout: signal edges in nanoseconds from the line start. */
static void write_line(FILE* file, const squid_scan_timing_t* timing) {
    const double tick_ns = 1e9 / GATE_CLOCK_TIMER_HZ;
    const double clock_ns = 1e9 / timing->pixel_clock_hz;
    /* The backend computes the offset with whole-nanosecond ticks (12 ns). */
    unsigned integer_tick_ns = 1000000000u / GATE_CLOCK_TIMER_HZ;
    unsigned fall_after_latch_ns = (GATE_CLOCK_FALL_TICKS + GATE_CLOCK_SYNC_LATENCY_TICKS) * integer_tick_ns;
    unsigned integer_clock_ns = 1000000000u / timing->pixel_clock_hz;
    unsigned latch_offset_clocks =
        SPV_SETUP_MARGIN_NS > fall_after_latch_ns
            ? (SPV_SETUP_MARGIN_NS - fall_after_latch_ns + integer_clock_ns - 1) / integer_clock_ns
            : 0u;
    unsigned low_ticks =
        (unsigned)(((unsigned long long)timing->gate_clock_low_ns * GATE_CLOCK_TIMER_HZ + 500000000u) / 1000000000u);
    double latch_start_ns = latch_offset_clocks * clock_ns;
    double gate_fall_ns = latch_start_ns + (GATE_CLOCK_FALL_TICKS + GATE_CLOCK_SYNC_LATENCY_TICKS) * tick_ns;
    unsigned data_start_clock = timing->latch_enable_clocks + timing->back_porch_clocks + latch_offset_clocks +
                                LATCH_TO_DATA_EXTRA_CLOCKS;
    fprintf(file,
            "  \"line\": {\"pixel_clock_hz\": %u, \"line_clocks\": %u, \"data_clocks\": %u, \"line_ns\": %u,\n"
            "           \"clock_ns\": %.1f, \"latch_offset_clocks\": %u,\n"
            "           \"latch_start_ns\": %.1f, \"latch_end_ns\": %.1f,\n"
            "           \"gate_fall_ns\": %.1f, \"gate_rise_ns\": %.1f,\n"
            "           \"data_start_ns\": %.1f, \"data_end_ns\": %.1f},\n",
            timing->pixel_clock_hz, timing->line_clocks, timing->data_clocks, timing->line_ns, clock_ns,
            latch_offset_clocks, latch_start_ns, latch_start_ns + timing->latch_enable_clocks * clock_ns,
            gate_fall_ns, gate_fall_ns + low_ticks * tick_ns, data_start_clock * clock_ns,
            (data_start_clock + timing->data_clocks) * clock_ns);
}

/* Writes the frame layout: lines, DMA list items and the decision point. */
static void write_frame(FILE* file, const squid_panel_timing_t* panel, const squid_scan_timing_t* timing) {
    int lead_hold_lines = panel->lead_in_lines - 1;
    int trailing_hold_lines = panel->trailing_lines - 1;
    int dma_lines = lead_hold_lines + panel->height + trailing_hold_lines;
    int decision_item = lead_hold_lines + panel->height * DECISION_POINT_PERCENT_OF_ROWS / 100;
    int row_bytes = panel->width / 4;
    int hold_block_rows = DMA_ITEM_MAX_BYTES / row_bytes;
    if (hold_block_rows > HOLD_BLOCK_MAX_ROWS) hold_block_rows = HOLD_BLOCK_MAX_ROWS;
    int hold_blocks = (dma_lines + hold_block_rows - 1) / hold_block_rows;
    int hold_decision_block = (decision_item + 1) / hold_block_rows - 1;
    fprintf(file,
            "  \"frame\": {\"width\": %u, \"height\": %u, \"frame_lines\": %u, \"frame_us\": %u,\n"
            "            \"frame_rate_millihertz\": %u, \"lead_hold_lines\": %d, \"trailing_hold_lines\": %d,\n"
            "            \"dma_lines\": %d, \"decision_item\": %d, \"decision_percent\": %d, \"row_bytes\": %d,\n"
            "            \"hold_block_rows\": %d, \"hold_blocks\": %d, \"hold_decision_block\": %d},\n",
            panel->width, panel->height, timing->frame_lines, timing->frame_us, timing->frame_rate_millihertz,
            lead_hold_lines, trailing_hold_lines, dma_lines, decision_item, DECISION_POINT_PERCENT_OF_ROWS,
            row_bytes, hold_block_rows, hold_blocks, hold_decision_block);
}

/* ------------------------------------------------------------------------- */
/* Example updates on the real engine                                         */
/* ------------------------------------------------------------------------- */

/* A pixel change to show: one 8-pixel group of the test row goes from `from_level` to `to_level`. */
typedef struct {
    uint8_t from_level;
    uint8_t to_level;
} shown_transition_t;

#define MAX_SHOWN_TRANSITIONS 16
#define MAX_RECORDED_FRAMES 256

/* What the recording sink saw: per scanned frame, each shown pixel's code. */
typedef struct {
    int shown_count;
    int frame_count;
    uint8_t codes[MAX_RECORDED_FRAMES][MAX_SHOWN_TRANSITIONS];
    bool rendered[MAX_RECORDED_FRAMES]; /* first frame of a run: rendered by the CPU */
    bool overflowed;
} recording_t;

/* Drive code of pixel `pixel` in a row packed first-pixel-high-bits. */
static uint8_t code_at(const uint8_t* drive_row, int pixel) {
    return (uint8_t)((drive_row[pixel / 4] >> (6 - 2 * (pixel % 4))) & 3u);
}

/* squid_frame_sink_t.scan_frame: records the shown pixels of row 0. */
static squid_err_t record_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                                int repeat_count) {
    recording_t* recording = context;
    (void)row_count;
    for (int repeat = 0; repeat < repeat_count; repeat++) {
        if (recording->frame_count >= MAX_RECORDED_FRAMES) {
            recording->overflowed = true;
            return SQUID_OK;
        }
        int frame = recording->frame_count++;
        recording->rendered[frame] = repeat == 0;
        for (int shown = 0; shown < recording->shown_count; shown++) {
            recording->codes[frame][shown] = code_at(drive_rows[0], shown * SQUID_RENDER_PIXEL_GROUP);
        }
    }
    return SQUID_OK;
}

/* Runs one update on a one-row engine and writes it as a JSON object. */
static bool write_update(FILE* file, const char* name, const char* table, const squid_waveform_t* waveform,
                         int mode, unsigned flags, const shown_transition_t* transitions, int transition_count,
                         bool last) {
    const int width = MAX_SHOWN_TRANSITIONS * SQUID_RENDER_PIXEL_GROUP;
    squid_engine_config_t config = {
        .width = width,
        .height = 1,
        .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
        .frame_buffer_count = 1,
    };
    squid_engine_t* engine = NULL;
    if (squid_engine_create(&config, &engine) != SQUID_OK) return false;
    uint8_t target[MAX_SHOWN_TRANSITIONS * SQUID_RENDER_PIXEL_GROUP / 2];
    uint8_t* glass = squid_engine_glass_state(engine);
    /* Groups not shown stay white -> white (unchanged). */
    memset(target, 0xFF, sizeof(target));
    memset(glass, 0xFF, sizeof(target));
    for (int shown = 0; shown < transition_count; shown++) {
        int first_byte = shown * SQUID_RENDER_PIXEL_GROUP / 2;
        memset(glass + first_byte, transitions[shown].from_level * 0x11, SQUID_RENDER_PIXEL_GROUP / 2);
        memset(target + first_byte, transitions[shown].to_level * 0x11, SQUID_RENDER_PIXEL_GROUP / 2);
    }
    static recording_t recording;
    memset(&recording, 0, sizeof(recording));
    recording.shown_count = transition_count;
    squid_frame_sink_t sink = {.context = &recording, .scan_frame = record_frame};
    squid_update_request_t request = {
        .target_image = target,
        .waveform = waveform,
        .mode = mode,
        .temperature_celsius = 25,
        .flags = flags,
    };
    squid_update_stats_t stats;
    squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
    squid_engine_destroy(engine);
    if (result != SQUID_OK || recording.overflowed) return false;

    fprintf(file,
            "    {\"name\": \"%s\", \"table\": \"%s\", \"table_phases\": %d, \"start_all_at_once\": %s,\n"
            "     \"frames_scanned\": %d, \"frames_rendered\": %d, \"discharge_frames\": %d, \"skipped_phases\": %d,\n"
            "     \"transitions\": [",
            name, table, stats.waveform_phases,
            (flags & SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE) ? "true" : "false", stats.frames_scanned,
            stats.frames_rendered, stats.discharge_frames, stats.skipped_phases);
    for (int shown = 0; shown < transition_count; shown++) {
        fprintf(file, "%s[%u, %u]", shown ? ", " : "", transitions[shown].from_level, transitions[shown].to_level);
    }
    fprintf(file, "],\n     \"rendered\": [");
    for (int frame = 0; frame < recording.frame_count; frame++) {
        fprintf(file, "%s%d", frame ? ", " : "", recording.rendered[frame] ? 1 : 0);
    }
    fprintf(file, "],\n     \"codes\": [\n");
    for (int frame = 0; frame < recording.frame_count; frame++) {
        fprintf(file, "       [");
        for (int shown = 0; shown < transition_count; shown++) {
            fprintf(file, "%s%u", shown ? ", " : "", recording.codes[frame][shown]);
        }
        fprintf(file, "]%s\n", frame + 1 < recording.frame_count ? "," : "");
    }
    fprintf(file, "     ]}%s\n", last ? "" : ",");
    return true;
}

int main(int argument_count, char** arguments) {
    if (argument_count != 2) {
        fprintf(stderr, "usage: %s <output.json>\n", arguments[0]);
        return 2;
    }
    const squid_panel_timing_t* panel = &squid_panel_ED047TC2_1216; /* the example panel */
    squid_scan_timing_t timing;
    if (squid_timing_derive(panel, PERIPHERAL_CLOCK_HZ, &timing, NULL) != SQUID_OK) {
        fprintf(stderr, "the panel timing does not derive\n");
        return 1;
    }
    squid_metalio_waveforms_init();
    const squid_waveform_t* gc16_table = squid_waveform_metalio_fast();
    const squid_waveform_t* du_table = squid_waveform_metalio();
    if (!gc16_table || !du_table) {
        fprintf(stderr, "the example waveforms could not be built\n");
        return 1;
    }

    FILE* file = fopen(arguments[1], "w");
    if (!file) {
        fprintf(stderr, "cannot write %s\n", arguments[1]);
        return 1;
    }
    fprintf(file, "{\n  \"generated_by\": \"tools/doc_data.c\",\n");
    write_line(file, &timing);
    write_frame(file, panel, &timing);

    /* A page of text to another: every change between black, two anti-aliasing
     * greys (levels 4 and 6), white, and unchanged white. */
    const shown_transition_t page_turn[] = {
        {15, 0}, {15, 4}, {15, 6}, {0, 15}, {4, 15}, {6, 15}, {0, 4},
        {0, 6},  {4, 0},  {6, 0},  {4, 6},  {6, 4},  {15, 15},
    };
    int page_turn_count = (int)(sizeof(page_turn) / sizeof(page_turn[0]));
    const shown_transition_t black_and_white[] = {{15, 0}, {0, 15}, {15, 15}};
    fprintf(file, "  \"updates\": [\n");
    bool all_written =
        write_update(file, "update_gc16", "GC16", gc16_table, SQUID_MODE_GC16, 0, page_turn, page_turn_count,
                     false) &&
        write_update(file, "update_gc16_at_once", "GC16", gc16_table, SQUID_MODE_GC16,
                     SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE, page_turn, page_turn_count, false) &&
        write_update(file, "update_du", "DU", du_table, SQUID_MODE_DU, 0, black_and_white, 3, true);
    fprintf(file, "  ]\n}\n");
    bool closed = fclose(file) == 0;
    if (!all_written || !closed) {
        fprintf(stderr, "writing %s failed\n", arguments[1]);
        return 1;
    }
    return 0;
}
