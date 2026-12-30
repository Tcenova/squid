/** @file
 * SQUID: hardware scan backend (ESP-IDF only).
 *
 * Sends frames of drive rows to a raw-parallel panel with little CPU work:
 * queueing a frame writes down its row addresses and returns; the hardware
 * scans the queued frames back to back (see squid_scan_queue_frame).
 *
 * Peripheral mapping:
 *
 *   LCD_CAM in RGB mode    pixel clock -> XCL    HSYNC -> XLE
 *                          DE -> XSTL            VSYNC -> SPV
 *                          D0..D7 -> source data
 *   GDMA, ESP32-S31        three slot lists, one item per line, each pointing
 *                          at a drive row, and one all-hold list; an
 *                          interrupt 90 % into each frame links the list
 *                          playing to the next (itself for a repeat)
 *   GDMA, ESP32-S3         a ring of three blocks of up to 16 lines in internal
 *                          RAM; an interrupt at the end of each block copies
 *                          the rows for it that come two blocks later
 *   MCPWM timer            CKV; restarted by every XLE rising edge, so it
 *                          cannot drift from the lines
 *
 * One frame, in lines (see squid_scan_timing_t.frame_lines):
 *
 *   line 0                     SPV low: the gate driver takes its start bit
 *   lines 1 .. lead_in-1       all-hold data (rows that no gate is on for)
 *   next `height` lines        the frame's drive rows
 *   next trailing-1 lines      all-hold data
 *   last line                  no data; its XLE latches the last row
 *
 * Every data line is latched by the XLE in the line after it, and shown
 * while that line's CKV is high. The gate driver takes SPV during the CKV low
 * pulse of line 0, and the first gate line is on during the 5th CKV high
 * after it (ED047TC1 datasheet, page 13), so row 0 goes in line lead_in = 3.
 *
 * One line (ED047TC1 datasheet page 13; details in scan_lcd.c):
 *
 *   SPV   ‾‾\_____________ ... (line 0 only) ... ____/‾‾‾‾
 *   XLE   ________/‾‾‾‾\____________________________________
 *   CKV   ‾‾‾‾‾‾‾‾‾‾\___________/‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾
 *         |-offset-|            (low for gate_clock_low_ns)
 *
 *   - line start: SPV (VSYNC) changes here
 *   - XLE starts latch_offset_clocks later, so SPV's edges clear CKV's low
 *     pulse by the panel's setup/hold limits
 *   - CKV falls just after XLE starts and rises after XLE ends: the sources
 *     switch while no gate line is on
 *   - the data window (XSTL) follows XLE; CKV idles high between scans
 *
 * The scan writes no panel power or output-enable lines: the board layer
 * (squid_power.h) owns those. With panel power off, scanning is harmless,
 * which is how the bring-up test runs it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_engine.h"
#include "squid_timing.h"
#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Widest data bus the pin table holds. */
#define SQUID_SCAN_MAX_DATA_PINS 16

/** GPIO numbers of the panel signals. */
typedef struct {
    int data_gpios[SQUID_SCAN_MAX_DATA_PINS]; /**< D0 first; panel.bus_width_bits are used */
    int pixel_clock_gpio;  /**< XCL */
    int latch_enable_gpio; /**< XLE; also read back to restart the CKV timer */
    int start_line_gpio;   /**< XSTL */
    int gate_start_gpio;   /**< SPV */
    int gate_clock_gpio;   /**< CKV */
} squid_scan_pins_t;

/** Scan backend options. Zero-initialise, then set panel and pins. */
typedef struct {
    const squid_panel_timing_t* panel; /**< panel timing; must outlive the scan */
    squid_scan_pins_t pins;            /**< where the panel signals are wired */

    /**
     * How far into each line XLE starts, in pixel clocks (LCD_CAM's HSYNC
     * position). SPV (VSYNC) changes at the line start, so this keeps its
     * edges clear of CKV's low pulse around XLE, as the panel's SPV setup and
     * hold limits require. 0 selects enough for 400 ns of SPV setup before
     * CKV falls (7 clocks at 20 MHz).
     */
    uint8_t latch_offset_clocks;

    /**
     * Set when drive rows may live in PSRAM; rows in internal RAM work either
     * way. On the ESP32-S31 the DMA is then allowed to read external memory. On
     * the ESP32-S3 the rows then hold while a flash write keeps PSRAM from being
     * read. It must be set there for rows in PSRAM: without it the interrupt
     * reads them during the write as well, and the chip crashes.
     */
    bool rows_may_be_in_external_memory;
} squid_scan_config_t;

/** Counters since squid_scan_create(), and timings of the last stream. */
typedef struct {
    uint32_t scans;            /**< frames queued (squid_scan_queue_frame calls, also via squid_scan_frame) */
    uint32_t streams;          /**< streams ended by squid_scan_finish */
    uint32_t frames_scanned;   /**< frames sent, repeats and filler frames included */
    /** LCD FIFO underruns seen, or on the ESP32-S3 rows copied too late (should
     * stay 0; each fails its stream). */
    uint32_t underruns;
    uint32_t timeouts;         /**< streams stopped because frames did not finish in time */
    /**
     * All-hold filler frames: the next frame was not queued by the decision
     * point (90 % into the frame before, on the ESP32-S3 at most 48 lines before
     * its end), or the decision itself came too late. Each one delays the update by a frame but keeps the frame period
     * exact.
     */
    uint32_t late_frames;
    /** Frames that ended before their decision point had run (should stay 0). */
    uint32_t missed_decisions;
    /** Decision points that ran after the DMA had reached the end of the
     * frame's list (should stay 0): the frame after was played, and booked,
     * as a filler. Counted in late_frames too. */
    uint32_t late_decisions;
    /** ESP32-S3: frames scanned again, because some of their rows could not be
     * read: during a flash write, or while the scheduler was suspended on the
     * interrupt's core. No drive is lost; each one delays the update by a frame. */
    uint32_t repeated_frames;
    uint32_t last_scan_us;     /**< duration of the last squid_scan_queue_frame call, waiting included */
    uint32_t last_prepare_us;  /**< part of it spent on taking over the rows (and, on the S31, on cache write-back) */
    /** The last stream, measured between frame-end interrupts. */
    uint32_t last_stream_frames;            /**< frame-end interrupts in the last stream */
    uint32_t last_stream_shortest_frame_us; /**< shortest time between two frame ends */
    uint32_t last_stream_longest_frame_us;  /**< longest time between two frame ends */
    uint32_t last_stream_average_frame_us; /**< first to last frame end, over the frames between */
    /** ESP32-S3: longest time between two copies of rows. With 960 pixels at
     * 20 MHz it is 350 to 400 us when nothing holds the interrupt up, and rows are
     * lost from about 1050 us (three blocks). */
    uint32_t last_stream_longest_refill_gap_us;
} squid_scan_stats_t;

/** The scan backend: the claimed peripherals and its DMA lists. */
typedef struct squid_scan squid_scan_t;

/**
 * Claims LCD_CAM, one GDMA channel and one MCPWM timer/operator/generator
 * (group 0), and routes the pins. Returns SQUID_ERR_TIMING when the panel
 * timing cannot be met, SQUID_ERR_UNSUPPORTED on a chip without this backend,
 * SQUID_ERR_STATE when LCD_CAM is already in use (a second scan, esp_lcd, or a
 * camera driver: the camera half shares the block).
 */
squid_err_t squid_scan_create(const squid_scan_config_t* config, squid_scan_t** scan_out);
/** Stops the scan and releases the peripherals. NULL is allowed. */
void squid_scan_destroy(squid_scan_t* scan);

/** The timing the hardware was programmed with (achieved pixel clock etc.). */
const squid_scan_timing_t* squid_scan_get_timing(const squid_scan_t* scan);

/** Most squid_scan_queue_frame() calls queued at once. */
#define SQUID_SCAN_QUEUE_SLOTS 3

/**
 * Frames are scanned as a stream: queued frames follow each other in
 * hardware with no gap, so the frame period stays exactly the panel timing's
 * frame_us (11.76 ms for 85 Hz) across a whole update. The waveforms assume
 * it: a pixel keeps the voltage of its last frame, so a gap between frames
 * drives it longer.
 *
 * squid_scan_queue_frame queues `repeat_count` frames of `rows` (one pointer
 * per panel row, row_count == panel height, each row width/4 bytes for an
 * 8-bit bus and 4-byte aligned; rows may repeat, e.g. one shared all-hold
 * row) and returns once they are queued. A stopped stream starts when the
 * queue is full or someone waits (squid_scan_wait_until_pending,
 * squid_scan_finish), so it begins with as many frames ready as possible.
 * The pointer table is only read during the call; the row data must stay
 * unchanged until the frames have been scanned. At most
 * SQUID_SCAN_QUEUE_SLOTS calls are queued at a time: the call waits for a slot.
 *
 * Once running, a frame queued later than 90 % into the frame before it (on
 * the ESP32-S3: later than 48 lines before the end of that frame) may miss that
 * frame's end: an all-hold frame is then scanned in between (see
 * squid_scan_stats_t.late_frames).
 *
 * squid_scan_wait_until_pending returns once at most `pending_calls_allowed`
 * queued calls have not been scanned yet. squid_scan_finish ends the stream:
 * it returns once every queued frame has been scanned and the scan stopped.
 * One task at a time may use these.
 *
 * SQUID_ERR_TIMING: frames did not finish in time (the scan was stopped), or
 * the LCD FIFO ran empty during the stream because row data came too slowly, or
 * rows were copied too late (ESP32-S3; the rest of the stream then holds).
 * After either the panel has received wrong data and shows neither the
 * old image nor the new one. squid_scan_wait_until_pending and
 * squid_scan_finish report it; squid_scan_queue_frame still accepts frames, so
 * a last all-hold frame can go out, and squid_scan_finish still ends the stream.
 */
squid_err_t squid_scan_queue_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                               int repeat_count);
/** Returns once at most `pending_calls_allowed` queued calls are unscanned. */
squid_err_t squid_scan_wait_until_pending(squid_scan_t* scan, int pending_calls_allowed);
/** Ends the stream: returns once every queued frame is scanned and the scan has stopped. */
squid_err_t squid_scan_finish(squid_scan_t* scan);

/**
 * Queues `repeat_count` frames of `rows` and finishes the stream: returns
 * when the last frame has been scanned (also any frames queued before).
 */
squid_err_t squid_scan_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                         int repeat_count);

/** A frame sink for squid_engine_update() that queues frames on this backend's stream. */
squid_frame_sink_t squid_scan_sink(squid_scan_t* scan);

/** Copies the counters into `stats_out`. */
void squid_scan_get_stats(const squid_scan_t* scan, squid_scan_stats_t* stats_out);

#ifdef __cplusplus
}
#endif
