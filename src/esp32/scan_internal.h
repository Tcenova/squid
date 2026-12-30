/*
 * SQUID: the scan backend's own header, for scan_lcd.c and the feeds.
 *
 * scan_lcd.c has what is the same on every chip: clocks, timing, CKV, the queue
 * and the choice of the next frame. How the rows of a frame get to LCD_CAM is
 * the feed, one file per chip:
 *   - scan_feed_direct.c (ESP32-S31): the DMA reads the rows where they are;
 *   - scan_feed_bounce.c (ESP32-S3): an interrupt copies them through a ring of
 *     blocks in internal RAM.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid/squid_scan.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/mcpwm_prelude.h"
#include "esp_err.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_private/gdma.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hal/lcd_hal.h"

/* Rows must start on this boundary (the engine aligns rows to 16 bytes). */
#define ROW_ADDRESS_ALIGNMENT 4

/** What a feed keeps; each feed defines it. */
typedef struct squid_scan_feed squid_scan_feed_t;

struct squid_scan {
    squid_scan_config_t config;
    squid_scan_timing_t timing;
    size_t row_bytes;

    /* LCD_CAM */
    lcd_hal_context_t lcd;
    intr_handle_t lcd_interrupt;
    bool lcd_bus_clock_acquired;
    bool lcd_core_clock_source_enabled;
    bool lcd_clock_source_enabled;

    /* GDMA: the channel, and what the chip's feed keeps for it. */
    gdma_channel_handle_t dma_channel;
    squid_scan_feed_t* feed;
    int data_line_count;     /* lead-in hold lines, panel rows, trailing hold lines */
    int leading_hold_lines;  /* all-hold lines between SPV and the first row */
    int trailing_hold_lines; /* all-hold lines after the last row */

    /* MCPWM: CKV */
    mcpwm_timer_handle_t gate_clock_timer;
    mcpwm_oper_handle_t gate_clock_operator;
    mcpwm_cmpr_handle_t gate_clock_rise_comparator;
    mcpwm_cmpr_handle_t gate_clock_fall_comparator;
    mcpwm_gen_handle_t gate_clock_generator;
    mcpwm_sync_handle_t line_start_sync; /* XLE rising edge: count to 0 */
    mcpwm_sync_handle_t parking_sync;    /* software: count to parking_ticks */
    uint32_t parking_ticks;
    int gate_clock_gpio;
    int gate_clock_idle_level;  /* CKV's level between scans (high) */
    squid_latch_placement_t latch; /* XLE's place in the line, after SPV's edges */
    uint32_t gate_clock_fall_ticks;   /* timer count (after XLE) at which CKV falls */
    uint32_t gate_clock_rise_ticks;   /* timer count at which CKV rises again */
    uint32_t gate_clock_signal; /* GPIO matrix index of the CKV generator output */
    bool gate_clock_timer_enabled;

    /*
     * The stream, shared with the interrupt handlers. Calls are numbered in
     * queue order (the numbers only grow; call n uses slot n % slots).
     * Written by the task: calls_queued (after the slot is ready), slot_repeats,
     * end_requested (both with release stores, read with acquire loads).
     * Written by the interrupts: calls_finished (at frame ends), stream_running
     * (cleared at the stop), the playing_* fields while the stream runs.
     */
    SemaphoreHandle_t progress; /* given whenever calls_finished or stream_running changes,
                                   and when a frame is scanned again */
    volatile uint32_t calls_queued;
    volatile uint32_t calls_finished;
    volatile int slot_repeats[SQUID_SCAN_QUEUE_SLOTS];
    volatile bool stream_running;
    volatile bool end_requested;
    volatile bool stop_at_frame_end;   /* decided: the LCD stops after the frame playing */
    uint32_t next_call;                /* the call to play after the one playing */
    uint32_t calls_finished_at_frame_end; /* chosen with the next frame: calls
                                             scanned once the frame playing ends */
    bool playing_hold;                 /* the frame playing is a filler hold frame */
    int playing_repeats_started;       /* frames of the playing call started so far */
    int resume_repeats_started;        /* >0: next_call was cut short by a late decision
                                          after this many of its frames */
    volatile uint32_t decisions;       /* frames whose successor was chosen, in this stream */
    volatile uint32_t stream_frames;   /* frames finished in this stream */
    int64_t first_frame_end_us;
    int64_t last_frame_end_us;
    uint32_t shortest_frame_us;
    uint32_t longest_frame_us;
    volatile uint32_t underruns;       /* since create, as the counters below */
    uint32_t underruns_at_stream_start;
    volatile uint32_t late_frames;
    volatile uint32_t missed_decisions;
    volatile uint32_t late_decisions;
    /* Only for a feed that copies rows (scan_feed_bounce.c). */
    volatile uint32_t repeated_frames; /* since create */
    uint32_t longest_refill_gap_us;    /* in this stream */

    squid_scan_stats_t stats;
};

/* ---- the choice of the next frame (scan_lcd.c) ---- */

/** The frame that follows the one playing. */
typedef enum {
    SQUID_SCAN_NEXT_REPEAT, /**< the same frame again */
    SQUID_SCAN_NEXT_CALL,   /**< the first frame of call next_call - 1 */
    SQUID_SCAN_NEXT_HOLD,   /**< an all-hold frame: a filler, or nothing follows */
} squid_scan_next_t;

/** True while the call playing has repeats that have not started. */
FORCE_INLINE_ATTR bool squid_scan_repeats_left(const squid_scan_t* scan) {
    int playing_slot = (int)((scan->next_call - 1) % SQUID_SCAN_QUEUE_SLOTS);
    return !scan->playing_hold && scan->playing_repeats_started < scan->slot_repeats[playing_slot];
}

/**
 * Chooses the frame after the one playing and updates the playing_* fields.
 * The feed calls it from its interrupt once per frame, before that frame ends,
 * and counts it in `decisions` when the DMA is set up for it. In IRAM.
 */
squid_scan_next_t squid_scan_choose_next_frame(squid_scan_t* scan);

/* ---- the feed (one implementation per chip) ---- */

/** Creates scan->dma_channel, connects it to LCD_CAM and creates scan->feed.
 * After an error squid_scan_feed_destroy() releases what was created. */
squid_err_t squid_scan_feed_create(squid_scan_t* scan);

/** Frees scan->feed (may be NULL). The DMA channel is already deleted. */
void squid_scan_feed_destroy(squid_scan_t* scan);

/** Takes the rows of a frame into a free queue slot. The row data stays where
 * it is and unchanged until the frame has been scanned. */
void squid_scan_feed_set_rows(squid_scan_t* scan, int slot, const uint8_t* const* rows, int row_count);

/** Prepares a stream that begins with `slot`; the DMA is stopped. Returns the
 * address of the DMA list item to start at. */
uintptr_t squid_scan_feed_prepare(squid_scan_t* scan, int slot);

/** Starts the LCD with lcd_ll_start(), at the end of the stream's start. A feed
 * that counts lines from here on takes the time together with it. */
void squid_scan_feed_start_lcd(squid_scan_t* scan);

/** At the end of every frame but the last, from the LCD interrupt. In IRAM.
 * `frames_ended` counts from the start of the stream. */
void squid_scan_feed_on_frame_end(squid_scan_t* scan, uint32_t frames_ended);

/* ---- errors ---- */

/* The SQUID error for an ESP-IDF error code. */
static inline squid_err_t squid_from_esp_error(esp_err_t error) {
    switch (error) {
        case ESP_OK: return SQUID_OK;
        case ESP_ERR_NO_MEM: return SQUID_ERR_NO_MEM;
        case ESP_ERR_NOT_FOUND: return SQUID_ERR_NOT_FOUND;
        case ESP_ERR_INVALID_ARG: return SQUID_ERR_ARG;
        default: return SQUID_ERR_IO;
    }
}

/* Logs a failed ESP-IDF call and returns from the calling function. The file
 * needs a TAG. */
#define RETURN_ON_ESP_ERROR(call, what)                                        \
    do {                                                                       \
        esp_err_t esp_error_code = (call);                                     \
        if (esp_error_code != ESP_OK) {                                        \
            ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(esp_error_code)); \
            return squid_from_esp_error(esp_error_code);                             \
        }                                                                      \
    } while (0)
