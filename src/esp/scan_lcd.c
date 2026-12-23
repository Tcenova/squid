/*
 * squid: LCD_CAM + GDMA + MCPWM scan backend. See squid_scan.h for the signal
 * mapping and the line layout.
 *
 * Only the ESP32-S31 is implemented so far. Other targets build a stub that
 * reports SQUID_ERR_ARG, so applications still link.
 *
 * Bring-up notes, all from working code on the Metalio E-Ink4-Plus (freeink's
 * epdiy fork, src/output_lcd/lcd_driver.c), not from documentation:
 *   - The LCD_CAM block on the S31 has a second clock gate and divider inside
 *     its own LCD_CLOCK register (clk_en, lcd_clk_sel, lcd_clkm_div_num) that
 *     ESP-IDF 6.1's low-level layer leaves at reset values: clock off and
 *     divide by 4. They are set by hand below.
 *   - D0..D7 on GPIO8..15 are the S31's direct (IOMUX) LCD data pads.
 *   - One pixel clock per byte with the data-only phase (no dummy byte, unlike
 *     the ESP32-S3).
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_scan.h"

#include <string.h>

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S31

#include "driver/gpio.h"
#include "driver/mcpwm_prelude.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_clk_tree.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_private/esp_clk_tree_common.h"
#include "esp_private/gdma.h"
#include "esp_private/gdma_link.h"
#include "esp_private/gpio.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hal/axi_dma_ll.h"
#include "hal/gdma_ll.h"
#include "hal/lcd_hal.h"
#include "hal/lcd_ll.h"
#include "hal/lcd_periph.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_struct.h"

static const char* TAG = "squid";

/* The LCD_CAM instance and its signals. The S31 has one. */
#define LCD_PANEL_ID 0

/* CKV timer resolution: 12.5 ns steps, from the 160 MHz PLL divided by 2. */
#define GATE_CLOCK_TIMER_RESOLUTION_HZ 80000000u

/*
 * CKV timer period: the longest the 16-bit timer allows (819 µs). XLE resets
 * the count every 17 µs, so during a scan the period never ends; outside a
 * scan it means the timer makes a pulse of its own at most once per 819 µs,
 * which leaves ample time to start and stop cleanly (see park_gate_clock).
 */
#define GATE_CLOCK_TIMER_PERIOD_TICKS 65535u

/*
 * Time from an XLE edge on the pin to the CKV timer's reset: the GPIO input
 * synchronizer and the timer's sync logic. Measured on the ESP32-S31 with the
 * bring-up app (both CKV edges came 50-62 ns late); taken off both compare
 * points so the edges land where the timing asks.
 */
#define GATE_CLOCK_SYNC_LATENCY_TICKS 4u

/* Where the CKV count is parked before a scan: this long after the fall, so
 * no edge is due until the period wraps (~800 µs later). */
#define GATE_CLOCK_PARKING_AFTER_FALL_TICKS 80u

/*
 * Where CKV's low pulse and XLE sit. Spec reasons (ED047TC1 datasheet, page
 * 13 "CKV & SPV timing" and "gate output timing"; section 6-3):
 *   - a gate line is on while CKV is high, so the source outputs, which XLE
 *     switches, should change while CKV is low: CKV falls as soon as the
 *     timer, restarted by XLE, can make it (~60 ns after XLE starts) and stays
 *     low for gate_clock_low_ns, past XLE's end (450 ns);
 *   - SPV must be low across one whole CKV low pulse: falling >= 100 ns
 *     before CKV falls (tSU) and rising >= 100 ns after CKV rises (tH), both
 *     at most twH - 100 ns. SPV is VSYNC, which changes at the line start, so
 *     XLE is placed far enough into the line for SPV_SETUP_MARGIN_NS of setup
 *     (7 clocks at 20 MHz: tSU ~410 ns, tH ~15.4 us);
 *   - CKV idles high between scans and its low pulse follows XLE in the same
 *     line, so a frame's first pulse needs no line before it;
 *   - the data window moves later with XLE, plus one clock, so the time from
 *     XLE's end to XSTL stays above tLEoff (200 ns).
 */
#define DEFAULT_GATE_CLOCK_FALL_DELAY_NS 0u
#define SPV_SETUP_MARGIN_NS 400u
#define SPV_MINIMUM_SETUP_HOLD_NS 100u
#define LATCH_TO_DATA_EXTRA_CLOCKS 1u

/* DMA list items on the AXI GDMA are 8-byte aligned (as in esp_lcd). */
#define DMA_LIST_ITEM_ALIGNMENT 8

/*
 * The all-hold list does not need an item per line: LCD_CAM cuts lines by its
 * own timing, not by DMA items, so one item may carry several rows of zeros.
 * Its items each read a block of this many zero rows (fewer if a block would
 * not fit in one item), which takes the list from one item per line (16 bytes
 * each, about 11 KB for the Plus) to one per block.
 */
#define HOLD_BLOCK_MAX_ROWS 8
#define DMA_ITEM_MAX_BYTES 4032 /* below the GDMA item limit of 4095, a multiple of 64 */

/* Burst length the DMA reads row data with. Rows are multiples of 16 bytes. */
#define DMA_BURST_BYTES 16

/* Rows must start on this boundary (the engine aligns rows to 16 bytes). */
#define ROW_ADDRESS_ALIGNMENT 4

/* Cache write-back is grouped into at most this many address ranges per frame. */
#define MAX_WRITE_BACK_RANGES 4

/* Extra time allowed for queued frames to finish, on top of twice their nominal duration. */
#define SCAN_TIMEOUT_MARGIN_MS 100u

/*
 * Where in a frame the stream decides what the DMA reads after it: at this
 * fraction of the panel rows, through a DMA "EOF" mark on that row's list
 * item. Late, so a frame queued during most of the frame still makes it (with
 * two frame buffers this is the render budget: about 0.9 frame, 10.6 ms at
 * 85 Hz); early enough (the last ~74 lines, ~1.25 ms) that the interrupt
 * normally runs well before the DMA reaches the end of the list. If it does
 * not, on_decision_point sees it from the DMA's position and books the frame
 * that follows as a filler (see DECISION_LATE_MARGIN_ITEMS).
 */
#define DECISION_POINT_PERCENT_OF_ROWS 90

/*
 * A decision is too late once the DMA has fetched one of a list's last this
 * many items: the last item's link may already have been read. Two items
 * leave a line (or a hold block) of margin between the check and the store.
 */
#define DECISION_LATE_MARGIN_ITEMS 2

/*
 * Offset of the link to the next item inside one GDMA list item
 * (gdma_link_list_item_t, private to ESP-IDF's gdma_link.c: a control word,
 * the buffer address, then the link). The stream rewrites that link from an
 * interrupt, where gdma_link_concat (in flash) may not be called. Checked
 * against a list mounted by ESP-IDF when the scan is created.
 */
#define DMA_ITEM_NEXT_LINK_OFFSET 8

/*
 * Offset of the buffer address in the same item. Queueing a frame rewrites
 * only the rows' buffer addresses (lengths and flags never change), straight
 * into the items: no mount table in internal RAM (11 KB on the Metalio
 * panel) and no per-item checks per frame. Checked at create like the link.
 */
#define DMA_ITEM_BUFFER_OFFSET 4

/*
 * One frame's DMA list: an item per line (lead-in hold lines, the panel rows,
 * trailing hold lines). Where the DMA goes after the last item is rewritten
 * per frame by the stream (see on_decision_point).
 */
typedef struct {
    gdma_link_list_handle_t list;
    uintptr_t head;                    /* address of the first item */
    volatile uintptr_t* tail_next_link; /* link field of the last item */
    uintptr_t late_from_item;          /* a decision is too late once the DMA has
                                          fetched this item or a later one */
} frame_list_t;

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

    /* GDMA: one list per queue slot, and one of all-hold lines that fills the
     * stream when no frame is queued in time. */
    gdma_channel_handle_t dma_channel;
    uint32_t dma_channel_id;          /* for reading the DMA's position from the interrupt */
    frame_list_t slot_lists[SQUID_SCAN_QUEUE_SLOTS];
    frame_list_t hold_list;
    uintptr_t dma_item_stride; /* bytes from one list item to the next (same in every list) */
    int decision_line; /* list item carrying the EOF mark (DECISION_POINT_PERCENT_OF_ROWS) */
    int hold_block_rows; /* zero rows behind hold_row, read by each item of hold_list */
    int data_line_count;
    int leading_hold_lines;  /* all-hold lines between SPV and the first row */
    int trailing_hold_lines; /* all-hold lines after the last row */
    uint8_t* hold_row;       /* hold_block_rows * row_bytes of zeros: every pixel holds */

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
    uint32_t latch_offset_clocks; /* XLE's place in the line, after SPV's edges */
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
    SemaphoreHandle_t progress; /* given whenever calls_finished or stream_running changes */
    volatile uint32_t calls_queued;
    volatile uint32_t calls_finished;
    volatile int slot_repeats[SQUID_SCAN_QUEUE_SLOTS];
    volatile bool stream_running;
    volatile bool end_requested;
    volatile bool stop_at_frame_end;   /* decided: the LCD stops after the frame playing */
    uint32_t next_call;                /* the call to play after the one playing */
    uint32_t calls_finished_at_frame_end; /* chosen at the decision point: calls
                                             scanned once the frame playing ends */
    bool playing_hold;                 /* the frame playing is a filler hold frame */
    int playing_repeats_started;       /* frames of the playing call started so far */
    int resume_repeats_started;        /* >0: next_call was cut short by a late decision
                                          after this many of its frames */
    const frame_list_t* playing_list;  /* list of the frame playing */
    volatile uint32_t decisions;       /* successors chosen in this stream */
    volatile uint32_t stream_frames;   /* frames finished in this stream */
    int64_t first_frame_end_us;
    int64_t last_frame_end_us;
    uint32_t shortest_frame_us;
    uint32_t longest_frame_us;
    volatile uint32_t underruns;
    volatile uint32_t late_frames;
    volatile uint32_t missed_decisions;
    volatile uint32_t late_decisions;

    squid_scan_stats_t stats;
};

/* ------------------------------------------------------------------------- */
/* CKV gating                                                                 */
/* ------------------------------------------------------------------------- */

/* The CKV pin follows the MCPWM generator only during a scan. Otherwise the
 * GPIO matrix disconnects it and the pin drives its GPIO level: the idle
 * level, high (set in create_gate_clock).
 * Plain register writes, so the interrupt handler may call them. */
FORCE_INLINE_ATTR void connect_gate_clock(squid_scan_t* scan) {
    GPIO.func_out_sel_cfg[scan->gate_clock_gpio].out_sel = scan->gate_clock_signal;
}

FORCE_INLINE_ATTR void disconnect_gate_clock(squid_scan_t* scan) {
    GPIO.func_out_sel_cfg[scan->gate_clock_gpio].out_sel = SIG_GPIO_OUT_IDX;
}

/* ------------------------------------------------------------------------- */
/* Interrupt                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * The stream's decision point, 90 % into every frame (a DMA EOF mark on that
 * line's list item). The DMA is reading the list of the frame playing and
 * will reach its end in about 1.25 ms; this chooses where it goes then, by
 * rewriting that list's last link (unless it is already too late, below):
 *   - the same list again, while the call playing has repeats left;
 *   - else the next queued call's list;
 *   - else, if the stream is ending, nowhere that matters: auto-next-frame is
 *     cleared so the LCD stops after this frame;
 *   - else the all-hold list: the next frame was not queued in time. A frame
 *     at 0 V keeps the frame period exact (no pixel keeps its drive longer
 *     than one frame) at the cost of a later update; counted in late_frames.
 * It also notes how many calls will have been scanned when the frame playing
 * ends; the frame-end interrupt publishes that in calls_finished. Reporting
 * a call done at its own frame end, not at the next decision point, gives the
 * task 0.9 of a frame to render the next one when the engine has
 * two frame buffers (it waits for the buffer of the call before the one
 * playing).
 */
static bool IRAM_ATTR on_decision_point(gdma_channel_handle_t channel, gdma_event_data_t* event,
                                        void* argument) {
    (void)channel;
    (void)event;
    squid_scan_t* scan = argument;
    if (!scan->stream_running || scan->stop_at_frame_end) return false;

    int playing_slot = (int)((scan->next_call - 1) % SQUID_SCAN_QUEUE_SLOTS);
    bool repeats_left =
        !scan->playing_hold && scan->playing_repeats_started < scan->slot_repeats[playing_slot];

    /*
     * Too late? Once the DMA has fetched one of the last items, it may have
     * read the last link already: the one the frame-end interrupt set to the
     * all-hold list. So a filler frame follows whatever is chosen now; book
     * it so. A call cut short by it resumes after the filler with the frames
     * it has left (the filler is a 0 V frame, as between runs).
     */
    uintptr_t fetched_item = axi_dma_ll_tx_get_prefetched_desc_addr(&AXI_DMA, scan->dma_channel_id);
    if (fetched_item < scan->playing_list->head || fetched_item >= scan->playing_list->late_from_item) {
        scan->late_decisions++;
        scan->late_frames++;
        if (repeats_left) {
            scan->resume_repeats_started = scan->playing_repeats_started;
            scan->next_call--;
        }
        scan->playing_hold = true;
        scan->playing_list = &scan->hold_list;
        scan->calls_finished_at_frame_end = scan->next_call;
        scan->decisions++;
        return false;
    }

    const frame_list_t* successor = &scan->hold_list;
    /* end_requested first: the task stores it after its last calls_queued, so
     * seeing it set means seeing every call queued before it. */
    bool end_requested = __atomic_load_n(&scan->end_requested, __ATOMIC_ACQUIRE);
    uint32_t calls_queued = __atomic_load_n(&scan->calls_queued, __ATOMIC_ACQUIRE);
    /* Unless the call playing repeats, it is done when this frame ends (a
     * filler hold frame plays no call: every call before next_call is done). */
    uint32_t finished_at_frame_end = scan->next_call;
    if (repeats_left) {
        successor = scan->playing_list;
        scan->playing_repeats_started++;
        finished_at_frame_end = scan->next_call - 1;
    } else if (scan->next_call != calls_queued) {
        successor = &scan->slot_lists[scan->next_call % SQUID_SCAN_QUEUE_SLOTS];
        scan->next_call++;
        scan->playing_hold = false;
        scan->playing_repeats_started = scan->resume_repeats_started + 1;
        scan->resume_repeats_started = 0;
    } else if (end_requested) {
        /* Settings only take effect through the update bit. */
        lcd_ll_enable_auto_next_frame(scan->lcd.dev, false);
        scan->lcd.dev->lcd_user.lcd_update_reg = 1;
        scan->stop_at_frame_end = true;
    } else {
        scan->playing_hold = true;
        scan->late_frames++;
    }
    *scan->playing_list->tail_next_link = successor->head;
    scan->playing_list = successor;
    scan->calls_finished_at_frame_end = finished_at_frame_end;
    scan->decisions++;
    return false;
}

/*
 * End of every frame: frame statistics, progress, and the stop. Frames follow
 * each other in hardware (auto-next-frame) until the decision point clears it.
 *
 * The frame now starting has not had its decision point yet. Its list's last
 * link is set to the all-hold list here, so that if that decision is missed
 * (the interrupt held off past the end of the list) the DMA plays a 0 V frame,
 * never a repeat of a drive frame or a stale slot. Slot lists are queued with
 * that link already; this covers a repeating list and the hold list itself.
 */
static void IRAM_ATTR lcd_interrupt_handler(void* argument) {
    squid_scan_t* scan = argument;
    lcd_cam_dev_t* lcd_device = scan->lcd.dev;
    uint32_t status = lcd_ll_get_interrupt_status(lcd_device);
    lcd_ll_clear_interrupt_status(lcd_device, status);

    if (status & LCD_LL_EVENT_UNDERRUN) scan->underruns++;
    if (!(status & LCD_LL_EVENT_VSYNC_END) || !scan->stream_running) return;

    /* The frame ending had its successor chosen at its decision point. */
    uint32_t frame_index = scan->stream_frames;
    if (scan->decisions < frame_index + 1) scan->missed_decisions++;
    scan->stream_frames = frame_index + 1;
    int64_t now_us = esp_timer_get_time();
    if (frame_index == 0) scan->first_frame_end_us = now_us;
    if (frame_index > 0) {
        uint32_t frame_us = (uint32_t)(now_us - scan->last_frame_end_us);
        if (frame_us < scan->shortest_frame_us) scan->shortest_frame_us = frame_us;
        if (frame_us > scan->longest_frame_us) scan->longest_frame_us = frame_us;
    }
    scan->last_frame_end_us = now_us;

    BaseType_t higher_priority_task_woken = pdFALSE;
    if (scan->stop_at_frame_end) {
        /* At once, before the free-running timer could start a pulse. */
        disconnect_gate_clock(scan);
        scan->calls_finished = scan->calls_queued;
        scan->stream_running = false;
        xSemaphoreGiveFromISR(scan->progress, &higher_priority_task_woken);
    } else {
        if (scan->decisions == frame_index + 1) {
            *scan->playing_list->tail_next_link = scan->hold_list.head;
        }
        if (scan->calls_finished_at_frame_end != scan->calls_finished) {
            scan->calls_finished = scan->calls_finished_at_frame_end;
            xSemaphoreGiveFromISR(scan->progress, &higher_priority_task_woken);
        }
    }
    if (higher_priority_task_woken) portYIELD_FROM_ISR();
}

/* ------------------------------------------------------------------------- */
/* Setup helpers                                                              */
/* ------------------------------------------------------------------------- */

/* The squid error for an ESP-IDF error code. */
static squid_err_t from_esp_error(esp_err_t error) {
    switch (error) {
        case ESP_OK: return SQUID_OK;
        case ESP_ERR_NO_MEM: return SQUID_ERR_NO_MEM;
        case ESP_ERR_NOT_FOUND: return SQUID_ERR_NOT_FOUND;
        case ESP_ERR_INVALID_ARG: return SQUID_ERR_ARG;
        default: return SQUID_ERR_IO;
    }
}

/* Logs a failed ESP-IDF call and returns from the calling function. */
#define RETURN_ON_ESP_ERROR(call, what)                                        \
    do {                                                                       \
        esp_err_t esp_error_code = (call);                                     \
        if (esp_error_code != ESP_OK) {                                        \
            ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(esp_error_code)); \
            return from_esp_error(esp_error_code);                             \
        }                                                                      \
    } while (0)

/* Rounds nanoseconds to timer ticks at `resolution_hz`. */
static uint32_t nanoseconds_to_ticks(uint32_t nanoseconds, uint32_t resolution_hz) {
    return (uint32_t)(((uint64_t)nanoseconds * resolution_hz + 500000000u) / 1000000000u);
}

/* Routes a peripheral output signal to a pin through the GPIO matrix, and keeps
 * the pin's input enabled so the signal can be read back (CKV sync, self-tests). */
static void route_output_signal(int gpio_number, int signal_index) {
    gpio_func_sel((gpio_num_t)gpio_number, PIN_FUNC_GPIO);
    gpio_set_direction((gpio_num_t)gpio_number, GPIO_MODE_INPUT_OUTPUT);
    esp_rom_gpio_connect_out_signal((uint32_t)gpio_number, (uint32_t)signal_index, false, false);
}

/*
 * Clocks for LCD_CAM, in the order esp_lcd's RGB driver uses, then the S31's
 * in-block clock gate (see the file comment). Fills scan->timing from the
 * pixel clock actually achieved.
 */
static squid_err_t start_lcd_clocks(squid_scan_t* scan) {
    PERIPH_RCC_ACQUIRE_ATOMIC(soc_lcd_rgb_signals[LCD_PANEL_ID].module, reference_count) {
        if (reference_count == 0) {
            lcd_ll_enable_bus_clock(LCD_PANEL_ID, true);
            lcd_ll_reset_register(LCD_PANEL_ID);
            lcd_ll_select_core_clk_src(LCD_PANEL_ID, LCD_CORE_CLK_SRC_DEFAULT);
            lcd_ll_set_core_clock_divider(LCD_PANEL_ID, 2, 0, 0);
        }
    }
    scan->lcd_bus_clock_acquired = true;
    lcd_hal_init(&scan->lcd, LCD_PANEL_ID);

    RETURN_ON_ESP_ERROR(esp_clk_tree_enable_src((soc_module_clk_t)LCD_CORE_CLK_SRC_DEFAULT, true),
                        "enable LCD core clock source");
    scan->lcd_core_clock_source_enabled = true;
    PERIPH_RCC_ATOMIC() { lcd_ll_enable_clock(scan->lcd.dev, true); }

    lcd_ll_mem_set_low_power_mode(scan->lcd.dev, LCD_LL_MEM_LP_MODE_SHUT_DOWN);
    lcd_ll_mem_power_by_pmu(scan->lcd.dev);
    lcd_ll_enable_trans_buffer(scan->lcd.dev, true);

    RETURN_ON_ESP_ERROR(esp_clk_tree_enable_src((soc_module_clk_t)LCD_CLK_SRC_DEFAULT, true),
                        "enable LCD clock source");
    scan->lcd_clock_source_enabled = true;
    uint32_t source_clock_hz = 0;
    RETURN_ON_ESP_ERROR(esp_clk_tree_src_get_freq_hz((soc_module_clk_t)LCD_CLK_SRC_DEFAULT,
                                                     ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                                     &source_clock_hz),
                        "read LCD clock source frequency");
    PERIPH_RCC_ATOMIC() { lcd_ll_select_clk_src(LCD_PANEL_ID, LCD_CLK_SRC_DEFAULT); }

    hal_utils_clk_div_t divider = {0};
    uint32_t pixel_clock_hz = lcd_hal_cal_pclk_freq(&scan->lcd, source_clock_hz,
                                                    scan->config.panel->pixel_clock_hz, &divider);
    if (pixel_clock_hz == 0) {
        ESP_LOGE(TAG, "no clock divider gives %u Hz", (unsigned)scan->config.panel->pixel_clock_hz);
        return SQUID_ERR_TIMING;
    }
    PERIPH_RCC_ATOMIC() {
        lcd_ll_set_group_clock_coeff(LCD_PANEL_ID, (int)divider.integer, (int)divider.denominator,
                                     (int)divider.numerator);
    }

    /* The in-block gate: on, the 160 MHz input, no further division. */
    scan->lcd.dev->lcd_clock.clk_en = 1;
    scan->lcd.dev->lcd_clock.lcd_clk_sel = 2;
    scan->lcd.dev->lcd_clock.lcd_clkm_div_num = 1;
    scan->lcd.dev->lcd_clock.lcd_clkm_div_a = 0;
    scan->lcd.dev->lcd_clock.lcd_clkm_div_b = 0;

    lcd_ll_reset(scan->lcd.dev);
    lcd_ll_fifo_reset(scan->lcd.dev);

    /* The achieved clock goes in as the peripheral clock, so the model's own
     * integer divider is 1 and the timing describes exactly what is sent. */
    squid_timing_report_t report;
    squid_err_t timing_result =
        squid_timing_derive(scan->config.panel, pixel_clock_hz, &scan->timing, &report);
    for (int issue = 0; issue < report.issue_count; issue++) {
        ESP_LOGE(TAG, "timing: %s", report.issues[issue]);
    }
    return timing_result;
}

/*
 * Chooses where CKV's low pulse and XLE sit (see the defaults at the top) and
 * checks the result against the panel's SPV setup and hold limits.
 */
static squid_err_t place_latch_in_line(squid_scan_t* scan) {
    const squid_scan_timing_t* timing = &scan->timing;
    /* The timer restarts a few ticks after XLE rises; the fall can come no
     * earlier than one tick after that. */
    uint32_t fall_delay_ticks = nanoseconds_to_ticks(scan->config.gate_clock_fall_delay_ns
                                                         ? scan->config.gate_clock_fall_delay_ns
                                                         : DEFAULT_GATE_CLOCK_FALL_DELAY_NS,
                                                     GATE_CLOCK_TIMER_RESOLUTION_HZ);
    uint32_t fall_ticks = fall_delay_ticks > GATE_CLOCK_SYNC_LATENCY_TICKS
                              ? fall_delay_ticks - GATE_CLOCK_SYNC_LATENCY_TICKS
                              : 1u;
    uint32_t low_ticks = nanoseconds_to_ticks(timing->gate_clock_low_ns, GATE_CLOCK_TIMER_RESOLUTION_HZ);
    scan->gate_clock_fall_ticks = fall_ticks;
    scan->gate_clock_rise_ticks = fall_ticks + low_ticks;
    uint32_t tick_ns = 1000000000u / GATE_CLOCK_TIMER_RESOLUTION_HZ;
    uint32_t fall_after_latch_ns = (fall_ticks + GATE_CLOCK_SYNC_LATENCY_TICKS) * tick_ns;
    uint32_t rise_after_latch_ns = fall_after_latch_ns + low_ticks * tick_ns;
    uint32_t clock_ns = 1000000000u / timing->pixel_clock_hz;
    if ((uint32_t)timing->latch_enable_clocks * clock_ns >= rise_after_latch_ns) {
        ESP_LOGE(TAG, "XLE (%u ns) must end before CKV rises (%u ns after XLE starts)",
                 (unsigned)(timing->latch_enable_clocks * clock_ns), (unsigned)rise_after_latch_ns);
        return SQUID_ERR_TIMING;
    }
    if (scan->config.gate_start_while_clock_high) {
        scan->latch_offset_clocks = 0; /* that mode has no CKV pulse in the SPV line */
        return SQUID_OK;
    }
    uint32_t offset_clocks = scan->config.latch_offset_clocks
                                 ? scan->config.latch_offset_clocks
                                 : (SPV_SETUP_MARGIN_NS > fall_after_latch_ns
                                        ? (SPV_SETUP_MARGIN_NS - fall_after_latch_ns + clock_ns - 1) / clock_ns
                                        : 0u);
    if (offset_clocks > 255u ||
        offset_clocks + LATCH_TO_DATA_EXTRA_CLOCKS > timing->front_porch_clocks) {
        ESP_LOGE(TAG, "XLE offset of %u clocks does not fit the %u-clock front porch",
                 (unsigned)offset_clocks, (unsigned)timing->front_porch_clocks);
        return SQUID_ERR_TIMING;
    }
    /* SPV changes at the line start; CKV's low pulse spans
     * [offset + fall after, offset + rise after] within the SPV line. */
    int32_t setup_ns = (int32_t)(offset_clocks * clock_ns + fall_after_latch_ns);
    int32_t hold_ns = (int32_t)timing->line_ns - (int32_t)(offset_clocks * clock_ns + rise_after_latch_ns);
    int32_t limit_ns = (int32_t)timing->gate_clock_high_ns - (int32_t)SPV_MINIMUM_SETUP_HOLD_NS;
    ESP_LOGI(TAG, "XLE %u clocks into the line: SPV setup %d ns, hold %d ns (allowed %u..%d)",
             (unsigned)offset_clocks, (int)setup_ns, (int)hold_ns,
             (unsigned)SPV_MINIMUM_SETUP_HOLD_NS, (int)limit_ns);
    if (setup_ns < (int32_t)SPV_MINIMUM_SETUP_HOLD_NS || setup_ns > limit_ns ||
        hold_ns < (int32_t)SPV_MINIMUM_SETUP_HOLD_NS || hold_ns > limit_ns) {
        ESP_LOGE(TAG, "SPV setup/hold outside the panel's limits");
        return SQUID_ERR_TIMING;
    }
    scan->latch_offset_clocks = offset_clocks;
    return SQUID_OK;
}

/* LCD_CAM in RGB mode: line and frame shape from scan->timing. */
static void configure_lcd_timing(squid_scan_t* scan) {
    lcd_cam_dev_t* lcd_device = scan->lcd.dev;
    const squid_panel_timing_t* panel = scan->config.panel;
    const squid_scan_timing_t* timing = &scan->timing;

    lcd_ll_set_clock_idle_level(lcd_device, false);
    lcd_ll_set_pixel_clock_edge(lcd_device, false);
    lcd_ll_enable_rgb_mode(lcd_device, true);
    lcd_ll_set_dma_read_stride(lcd_device, panel->bus_width_bits);
    lcd_ll_set_data_wire_width(lcd_device, panel->bus_width_bits);
    lcd_ll_enable_color_convert(lcd_device, false);
    lcd_ll_reverse_wire_bit_order(lcd_device, false);
    lcd_ll_set_phase_cycles(lcd_device, 0, 0, 1); /* data phase only */
    lcd_ll_enable_output_always_on(lcd_device, true);

    /* Idle levels; each signal pulses to the opposite level.
     * XLE (HSYNC) idles low, SPV (VSYNC) idles high, XSTL (DE) idles high. */
    lcd_ll_set_idle_level(lcd_device, false, true, true);
    lcd_ll_set_blank_cycles(lcd_device, 1, 1);

    /* XLE moved latch_offset clocks into the line (see the defaults above);
     * the data window follows it, out of the front porch. */
    uint32_t data_delay_clocks = scan->latch_offset_clocks
                                     ? scan->latch_offset_clocks + LATCH_TO_DATA_EXTRA_CLOCKS
                                     : 0;
    lcd_ll_set_horizontal_timing(lcd_device, timing->latch_enable_clocks,
                                 timing->back_porch_clocks + data_delay_clocks, timing->data_clocks,
                                 timing->front_porch_clocks - data_delay_clocks);
    /* One SPV line, no back porch (lead-in lines carry all-hold data instead),
     * the data lines, and one final line without data. */
    lcd_ll_set_vertical_timing(lcd_device, 1, 0, (uint32_t)scan->data_line_count, 1);

    /* XLE in every line, including the SPV line and the final one: CKV is
     * restarted from it, and the final XLE latches the last data line. */
    lcd_ll_enable_output_hsync_in_porch_region(lcd_device, !scan->config.gate_start_while_clock_high);
    lcd_ll_set_hsync_position(lcd_device, scan->latch_offset_clocks);
    lcd_ll_enable_auto_next_frame(lcd_device, false);

    /* Load the settings now. Otherwise the first scan's first frame starts on
     * the reset values (seen on hardware: 137 SPV pulses in one scan). */
    lcd_device->lcd_user.lcd_update_reg = 1;
}

/* Installs the LCD_CAM interrupt (frame end and FIFO underrun), in IRAM. */
static squid_err_t install_lcd_interrupt(squid_scan_t* scan) {
    int flags = ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_INTRDISABLED | ESP_INTR_FLAG_SHARED |
                ESP_INTR_FLAG_LOWMED;
    uint32_t events = LCD_LL_EVENT_VSYNC_END | LCD_LL_EVENT_UNDERRUN;
    RETURN_ON_ESP_ERROR(
        esp_intr_alloc_intrstatus(soc_lcd_rgb_signals[LCD_PANEL_ID].irq_id, flags,
                                  (uint32_t)lcd_ll_get_interrupt_status_reg(scan->lcd.dev), events,
                                  lcd_interrupt_handler, scan, &scan->lcd_interrupt),
        "allocate LCD interrupt");
    PERIPH_RCC_ATOMIC() { lcd_ll_enable_interrupt(scan->lcd.dev, events, true); }
    lcd_ll_clear_interrupt_status(scan->lcd.dev, UINT32_MAX);
    esp_intr_enable(scan->lcd_interrupt);
    return SQUID_OK;
}

/*
 * Creates one DMA list with an item per mount and checks that ESP-IDF laid it
 * out as the stream expects: it writes links (and, in slot lists, row
 * addresses) straight into the items, so the tail must loop to the head, each
 * item must hold the buffer it was mounted with (one item per mount), and the
 * items must not sit behind a cache.
 */
static squid_err_t create_frame_list(const gdma_buffer_mount_config_t* mounts, int mount_count,
                                     frame_list_t* frame_list_out) {
    gdma_link_list_config_t list_config = {
        .item_alignment = DMA_LIST_ITEM_ALIGNMENT,
        .num_items = (size_t)mount_count,
        .flags.check_owner = false,
    };
    esp_err_t esp_result = gdma_new_link_list(&list_config, &frame_list_out->list);
    if (esp_result == ESP_OK) {
        esp_result = gdma_link_mount_buffers(frame_list_out->list, 0, mounts, (size_t)mount_count, NULL);
    }
    if (esp_result != ESP_OK) {
        ESP_LOGE(TAG, "create and mount a DMA list: %s", esp_err_to_name(esp_result));
        return SQUID_ERR_STATE;
    }
    frame_list_out->head = gdma_link_get_head_addr(frame_list_out->list);
    uintptr_t tail_item = gdma_link_get_item_addr(frame_list_out->list, -1);
    int late_from_index = mount_count - DECISION_LATE_MARGIN_ITEMS;
    if (late_from_index < 1) late_from_index = 1;
    frame_list_out->late_from_item = gdma_link_get_item_addr(frame_list_out->list, late_from_index);
    frame_list_out->tail_next_link = (volatile uintptr_t*)(tail_item + DMA_ITEM_NEXT_LINK_OFFSET);
    bool laid_out_as_expected = *frame_list_out->tail_next_link == frame_list_out->head &&
                                esp_cache_get_line_size_by_addr((const void*)tail_item) == 0;
    /* The late-decision check compares addresses: items must ascend. */
    uintptr_t previous_item = 0;
    for (int item = 0; item < mount_count && laid_out_as_expected; item++) {
        uintptr_t item_address = gdma_link_get_item_addr(frame_list_out->list, item);
        uintptr_t buffer_field = item_address + DMA_ITEM_BUFFER_OFFSET;
        laid_out_as_expected = *(volatile uintptr_t*)buffer_field == (uintptr_t)mounts[item].buffer &&
                               item_address > previous_item;
        previous_item = item_address;
    }
    if (!laid_out_as_expected) {
        ESP_LOGE(TAG, "DMA list items are not laid out as this backend expects");
        return SQUID_ERR_STATE;
    }
    return SQUID_OK;
}

/* Allocates the AXI GDMA channel and connects it to LCD_CAM. */
static squid_err_t create_dma(squid_scan_t* scan) {
    gdma_channel_alloc_config_t channel_config = {.flags.isr_cache_safe = true};
    RETURN_ON_ESP_ERROR(gdma_new_axi_channel(&channel_config, &scan->dma_channel, NULL),
                        "allocate DMA channel");
    RETURN_ON_ESP_ERROR(gdma_connect(scan->dma_channel, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0)),
                        "connect DMA to LCD");
    /* The decision point reads the channel's fetched-item register directly
     * (AXI_DMA, the S31's one AXI GDMA group; gdma numbers the AXI groups
     * from GDMA_LL_AXI_GROUP_START_ID, as gdma_hal_axi.c does). */
    int dma_group_id = -1;
    int dma_channel_id = -1;
    RETURN_ON_ESP_ERROR(gdma_get_group_channel_id(scan->dma_channel, &dma_group_id, &dma_channel_id),
                        "read DMA channel id");
    if (AXI_DMA_LL_GET_HW(dma_group_id - GDMA_LL_AXI_GROUP_START_ID) != &AXI_DMA || dma_channel_id < 0) {
        ESP_LOGE(TAG, "unexpected AXI DMA group %d channel %d", dma_group_id, dma_channel_id);
        return SQUID_ERR_STATE;
    }
    scan->dma_channel_id = (uint32_t)dma_channel_id;

    /* The list is reused for every repeat: the hardware must neither check nor
     * clear the items' owner bits. */
    gdma_strategy_config_t strategy = {
        .owner_check = false,
        .auto_update_desc = false,
        .eof_till_data_popped = false,
    };
    RETURN_ON_ESP_ERROR(gdma_apply_strategy(scan->dma_channel, &strategy), "set DMA strategy");

    gdma_transfer_config_t transfer = {
        .max_data_burst_size = DMA_BURST_BYTES,
        .access_ext_mem = scan->config.rows_may_be_in_external_memory,
    };
    RETURN_ON_ESP_ERROR(gdma_config_transfer(scan->dma_channel, &transfer), "configure DMA");

    /* The shared block of zero rows: the slot lists' hold lines read its
     * first row, the all-hold list reads it whole. */
    scan->hold_block_rows = (int)(DMA_ITEM_MAX_BYTES / scan->row_bytes);
    if (scan->hold_block_rows > HOLD_BLOCK_MAX_ROWS) scan->hold_block_rows = HOLD_BLOCK_MAX_ROWS;
    if (scan->hold_block_rows < 1) return SQUID_ERR_ARG; /* a row longer than one DMA item */
    size_t hold_block_bytes = (size_t)scan->hold_block_rows * scan->row_bytes;
    scan->hold_row = heap_caps_aligned_calloc(16, 1, hold_block_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    /* Only needed to build the lists: CPU-only, so PSRAM when there is some. */
    gdma_buffer_mount_config_t* line_mounts =
        heap_caps_calloc((size_t)scan->data_line_count, sizeof(*line_mounts), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line_mounts) {
        line_mounts = heap_caps_calloc((size_t)scan->data_line_count, sizeof(*line_mounts),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!line_mounts || !scan->hold_row) {
        heap_caps_free(line_mounts);
        return SQUID_ERR_NO_MEM;
    }
    if (esp_cache_get_line_size_by_addr(scan->hold_row) > 0) {
        esp_cache_msync(scan->hold_row, hold_block_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }

    /* Slot lists: an item per line, every one on the first zero row until a
     * frame points its rows elsewhere. */
    scan->decision_line =
        scan->leading_hold_lines + scan->config.panel->height * DECISION_POINT_PERCENT_OF_ROWS / 100;
    for (int line = 0; line < scan->data_line_count; line++) {
        line_mounts[line].buffer = scan->hold_row;
        line_mounts[line].buffer_alignment = ROW_ADDRESS_ALIGNMENT;
        line_mounts[line].length = scan->row_bytes;
    }
    line_mounts[scan->decision_line].flags.mark_eof = true;
    /* Mounted looping to its own head; the stream rewrites that link. */
    line_mounts[scan->data_line_count - 1].flags.mark_final = GDMA_FINAL_LINK_TO_HEAD;
    squid_err_t result = SQUID_OK;
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS && result == SQUID_OK; slot++) {
        result = create_frame_list(line_mounts, scan->data_line_count, &scan->slot_lists[slot]);
    }
    /* The stream writes each frame's row addresses into the slot lists'
     * items, so it relies on one item per line, evenly spaced, alike in every
     * slot list. */
    if (result == SQUID_OK) {
        scan->dma_item_stride = gdma_link_get_item_addr(scan->slot_lists[0].list, 1) - scan->slot_lists[0].head;
    }
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS && result == SQUID_OK; slot++) {
        const frame_list_t* slot_list = &scan->slot_lists[slot];
        uintptr_t stride = gdma_link_get_item_addr(slot_list->list, 1) - slot_list->head;
        uintptr_t tail_item = gdma_link_get_item_addr(slot_list->list, -1);
        if (stride != scan->dma_item_stride ||
            tail_item != slot_list->head + stride * (uintptr_t)(scan->data_line_count - 1)) {
            ESP_LOGE(TAG, "DMA list items are not evenly spaced");
            result = SQUID_ERR_STATE;
        }
    }

    /* The all-hold list: the same lines, in blocks. Its EOF mark ends the last
     * block that ends at or before the slot lists' decision line, so the
     * decision never comes later in a hold frame than in a real one. */
    if (result == SQUID_OK) {
        int block_count = (scan->data_line_count + scan->hold_block_rows - 1) / scan->hold_block_rows;
        int decision_block = (scan->decision_line + 1) / scan->hold_block_rows - 1;
        if (decision_block < 0) decision_block = 0;
        memset(line_mounts, 0, sizeof(*line_mounts) * (size_t)block_count);
        for (int block = 0; block < block_count; block++) {
            int rows_left = scan->data_line_count - block * scan->hold_block_rows;
            int rows = rows_left < scan->hold_block_rows ? rows_left : scan->hold_block_rows;
            line_mounts[block].buffer = scan->hold_row;
            line_mounts[block].buffer_alignment = ROW_ADDRESS_ALIGNMENT;
            line_mounts[block].length = (size_t)rows * scan->row_bytes;
        }
        line_mounts[decision_block].flags.mark_eof = true;
        line_mounts[block_count - 1].flags.mark_final = GDMA_FINAL_LINK_TO_HEAD;
        result = create_frame_list(line_mounts, block_count, &scan->hold_list);
    }
    heap_caps_free(line_mounts);
    if (result != SQUID_OK) return result;

    gdma_tx_event_callbacks_t callbacks = {.on_trans_eof = on_decision_point};
    RETURN_ON_ESP_ERROR(gdma_register_tx_event_callbacks(scan->dma_channel, &callbacks, scan),
                        "register DMA decision-point callback");
    return SQUID_OK;
}

/*
 * CKV: an up-counting MCPWM timer whose count is reset to 0 by every XLE
 * rising edge. Its period is far longer than a line, so it never wraps on
 * its own while lines are running. Between scans the pin is disconnected from
 * the timer and held at its idle level, high (see connect_gate_clock).
 */
static squid_err_t create_gate_clock(squid_scan_t* scan) {
    const squid_scan_timing_t* timing = &scan->timing;
    uint32_t line_ticks = nanoseconds_to_ticks(timing->line_ns, GATE_CLOCK_TIMER_RESOLUTION_HZ);
    if (line_ticks + GATE_CLOCK_PARKING_AFTER_FALL_TICKS + 1000u > GATE_CLOCK_TIMER_PERIOD_TICKS) {
        ESP_LOGE(TAG, "line too long for the CKV timer");
        return SQUID_ERR_TIMING;
    }
    uint32_t fall_ticks = scan->gate_clock_fall_ticks;
    uint32_t rise_ticks = scan->gate_clock_rise_ticks;

    mcpwm_timer_config_t timer_config = {
        .group_id = 0,
        .clk_src = MCPWM_TIMER_CLK_SRC_DEFAULT,
        .resolution_hz = GATE_CLOCK_TIMER_RESOLUTION_HZ,
        .count_mode = MCPWM_TIMER_COUNT_MODE_UP,
        .period_ticks = GATE_CLOCK_TIMER_PERIOD_TICKS,
    };
    RETURN_ON_ESP_ERROR(mcpwm_new_timer(&timer_config, &scan->gate_clock_timer), "create CKV timer");

    mcpwm_operator_config_t operator_config = {.group_id = 0};
    RETURN_ON_ESP_ERROR(mcpwm_new_operator(&operator_config, &scan->gate_clock_operator),
                        "create CKV operator");
    RETURN_ON_ESP_ERROR(mcpwm_operator_connect_timer(scan->gate_clock_operator, scan->gate_clock_timer),
                        "connect CKV operator");

    mcpwm_comparator_config_t comparator_config = {.flags.update_cmp_on_tez = true};
    RETURN_ON_ESP_ERROR(mcpwm_new_comparator(scan->gate_clock_operator, &comparator_config,
                                             &scan->gate_clock_rise_comparator),
                        "create CKV rise comparator");
    RETURN_ON_ESP_ERROR(mcpwm_new_comparator(scan->gate_clock_operator, &comparator_config,
                                             &scan->gate_clock_fall_comparator),
                        "create CKV fall comparator");
    RETURN_ON_ESP_ERROR(mcpwm_comparator_set_compare_value(scan->gate_clock_rise_comparator, rise_ticks),
                        "set CKV rise");
    RETURN_ON_ESP_ERROR(mcpwm_comparator_set_compare_value(scan->gate_clock_fall_comparator, fall_ticks),
                        "set CKV fall");

    mcpwm_generator_config_t generator_config = {.gen_gpio_num = scan->config.pins.gate_clock_gpio};
    RETURN_ON_ESP_ERROR(mcpwm_new_generator(scan->gate_clock_operator, &generator_config,
                                            &scan->gate_clock_generator),
                        "create CKV generator");
    /* Remember the generator's matrix signal, then park the pin at its idle level. */
    scan->gate_clock_gpio = scan->config.pins.gate_clock_gpio;
    scan->gate_clock_signal = GPIO.func_out_sel_cfg[scan->gate_clock_gpio].out_sel;
    scan->gate_clock_idle_level = 1; /* high: see the placement notes at the top */
    gpio_set_level((gpio_num_t)scan->gate_clock_gpio, scan->gate_clock_idle_level);
    disconnect_gate_clock(scan);
    RETURN_ON_ESP_ERROR(
        mcpwm_generator_set_action_on_compare_event(
            scan->gate_clock_generator,
            MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, scan->gate_clock_rise_comparator,
                                           MCPWM_GEN_ACTION_HIGH)),
        "CKV rise action");
    RETURN_ON_ESP_ERROR(
        mcpwm_generator_set_action_on_compare_event(
            scan->gate_clock_generator,
            MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, scan->gate_clock_fall_comparator,
                                           MCPWM_GEN_ACTION_LOW)),
        "CKV fall action");
    /* If XLE stops, return to the idle level at the timer's own period end. */
    RETURN_ON_ESP_ERROR(
        mcpwm_generator_set_action_on_timer_event(
            scan->gate_clock_generator,
            MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, MCPWM_TIMER_EVENT_FULL,
                                         MCPWM_GEN_ACTION_HIGH)),
        "CKV period-end action");

    /* XLE is read back from its own pin; the LCD output is routed to it later. */
    mcpwm_gpio_sync_src_config_t sync_config = {
        .group_id = 0,
        .gpio_num = scan->config.pins.latch_enable_gpio,
    };
    RETURN_ON_ESP_ERROR(mcpwm_new_gpio_sync_src(&sync_config, &scan->line_start_sync),
                        "create XLE sync source");
    mcpwm_timer_sync_phase_config_t phase_config = {
        .sync_src = scan->line_start_sync,
        .count_value = 0,
        .direction = MCPWM_TIMER_DIRECTION_UP,
    };
    RETURN_ON_ESP_ERROR(mcpwm_timer_set_phase_on_sync(scan->gate_clock_timer, &phase_config),
                        "sync CKV timer to XLE");
    mcpwm_soft_sync_config_t parking_config = {};
    RETURN_ON_ESP_ERROR(mcpwm_new_soft_sync_src(&parking_config, &scan->parking_sync),
                        "create CKV parking sync");
    /* Parked past the rise: no edge is due until the next XLE. */
    scan->parking_ticks = rise_ticks + GATE_CLOCK_PARKING_AFTER_FALL_TICKS;

    RETURN_ON_ESP_ERROR(mcpwm_timer_enable(scan->gate_clock_timer), "enable CKV timer");
    scan->gate_clock_timer_enabled = true;
    RETURN_ON_ESP_ERROR(mcpwm_timer_start_stop(scan->gate_clock_timer, MCPWM_TIMER_START_NO_STOP),
                        "start CKV timer");
    ESP_LOGI(TAG, "CKV: rise %u, fall %u, period %u ticks at %u Hz", (unsigned)rise_ticks,
             (unsigned)fall_ticks, (unsigned)timer_config.period_ticks,
             (unsigned)GATE_CLOCK_TIMER_RESOLUTION_HZ);
    return SQUID_OK;
}

/* Data pins use the direct IOMUX pads when they match, else the GPIO matrix.
 * Control signals always go through the GPIO matrix. */
static squid_err_t route_lcd_pins(squid_scan_t* scan) {
    const squid_scan_pins_t* pins = &scan->config.pins;
    const soc_lcd_rgb_signal_desc_t* signals = &soc_lcd_rgb_signals[LCD_PANEL_ID];
    const soc_lcd_rgb_iomux_desc_t* iomux = &soc_lcd_rgb_iomux_descs[LCD_PANEL_ID];

    for (int bit = 0; bit < scan->config.panel->bus_width_bits; bit++) {
        int gpio_number = pins->data_gpios[bit];
        if (gpio_number == iomux->data_pins[bit].gpio_num) {
            RETURN_ON_ESP_ERROR(gpio_iomux_output((gpio_num_t)gpio_number, iomux->data_pins[bit].func),
                                "route data pin through IOMUX");
        } else {
            route_output_signal(gpio_number, signals->data_sigs[bit]);
        }
    }
    route_output_signal(pins->pixel_clock_gpio, signals->pclk_sig);
    route_output_signal(pins->latch_enable_gpio, signals->hsync_sig);
    route_output_signal(pins->start_line_gpio, signals->de_sig);
    route_output_signal(pins->gate_start_gpio, signals->vsync_sig);
    return SQUID_OK;
}

/* ------------------------------------------------------------------------- */
/* Per-frame work                                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    uintptr_t start;
    uintptr_t end;
} address_range_t;

/*
 * Writes the CPU cache back to memory for every row the DMA will read. Rows
 * are grouped into a few address ranges (the frame buffer, the shared hold
 * row) so that the cache is walked once per range instead of once per row.
 */
static void write_back_rows(const squid_scan_t* scan, const uint8_t* const* rows, int row_count) {
    address_range_t ranges[MAX_WRITE_BACK_RANGES];
    int range_count = 0;
    for (int row = 0; row < row_count; row++) {
        uintptr_t row_start = (uintptr_t)rows[row];
        uintptr_t row_end = row_start + scan->row_bytes;
        int range_index = 0;
        for (; range_index < range_count; range_index++) {
            address_range_t* range = &ranges[range_index];
            bool touches = row_start <= range->end && row_end >= range->start;
            if (touches) {
                if (row_start < range->start) range->start = row_start;
                if (row_end > range->end) range->end = row_end;
                break;
            }
        }
        if (range_index < range_count) continue;
        if (range_count < MAX_WRITE_BACK_RANGES) {
            ranges[range_count++] = (address_range_t){row_start, row_end};
        } else {
            /* Out of slots: widen the last range. Rarely used; still correct. */
            address_range_t* range = &ranges[range_count - 1];
            if (row_start < range->start) range->start = row_start;
            if (row_end > range->end) range->end = row_end;
        }
    }
    for (int range_index = 0; range_index < range_count; range_index++) {
        void* start = (void*)ranges[range_index].start;
        if (esp_cache_get_line_size_by_addr(start) == 0) continue; /* not cached */
        esp_cache_msync(start, ranges[range_index].end - ranges[range_index].start,
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
}

/*
 * Points a slot's DMA list at this frame's rows. The hold lines around them
 * keep pointing at the hold row, as mounted at create; only the rows'
 * buffer addresses change (see DMA_ITEM_BUFFER_OFFSET).
 */
static void mount_rows(squid_scan_t* scan, frame_list_t* frame_list, const uint8_t* const* rows,
                       int row_count) {
    uintptr_t buffer_field =
        frame_list->head + scan->dma_item_stride * (uintptr_t)scan->leading_hold_lines + DMA_ITEM_BUFFER_OFFSET;
    for (int row = 0; row < row_count; row++) {
        *(volatile uintptr_t*)buffer_field = (uintptr_t)rows[row];
        buffer_field += scan->dma_item_stride;
    }
}

/* Stops LCD, DMA and CKV, whatever state they are in. */
static void stop_scan_hardware(squid_scan_t* scan) {
    disconnect_gate_clock(scan);
    lcd_ll_stop(scan->lcd.dev);
    gdma_stop(scan->dma_channel);
}

/*
 * Puts the CKV timer where it makes no edge for ~800 µs: past this line's
 * fall, output low. A software sync loads the count; then XLE takes over as
 * the sync source again. The first XLE of the scan arrives long before the
 * timer could wrap, so CKV's first pulse is the one in the SPV line.
 */
static void park_gate_clock(squid_scan_t* scan) {
    mcpwm_timer_sync_phase_config_t parking = {
        .sync_src = scan->parking_sync,
        .count_value = scan->parking_ticks,
        .direction = MCPWM_TIMER_DIRECTION_UP,
    };
    mcpwm_timer_set_phase_on_sync(scan->gate_clock_timer, &parking);
    mcpwm_soft_sync_activate(scan->parking_sync);
    /* One-shot to the idle level; the next compare event takes over. */
    mcpwm_generator_set_force_level(scan->gate_clock_generator, scan->gate_clock_idle_level, false);
    mcpwm_timer_sync_phase_config_t line_start = {
        .sync_src = scan->line_start_sync,
        .count_value = 0,
        .direction = MCPWM_TIMER_DIRECTION_UP,
    };
    mcpwm_timer_set_phase_on_sync(scan->gate_clock_timer, &line_start);
}

/* Calls queued and not yet scanned. */
static uint32_t pending_calls(const squid_scan_t* scan) {
    return scan->calls_queued - scan->calls_finished;
}

/* Stops everything after a timeout; every queued call counts as finished. */
static void abort_stream(squid_scan_t* scan) {
    stop_scan_hardware(scan);
    scan->stream_running = false;
    scan->calls_finished = scan->calls_queued;
    scan->stats.timeouts++;
}

/*
 * The stream starts as late as possible, so it begins with as many frames
 * ready as there are: when the queue is full, or when someone waits for
 * queued frames (wait_until_pending, finish).
 */
static void start_stream(squid_scan_t* scan);

/* Starts the stream when it is stopped and frames are queued. */
static void start_stream_if_stopped(squid_scan_t* scan) {
    if (!scan->stream_running && pending_calls(scan) > 0) start_stream(scan);
}

/*
 * Waits for the interrupts to report progress, for at most twice the time
 * the frames still queued take (plus a margin). On a timeout the stream is
 * stopped.
 */
static squid_err_t wait_for_progress(squid_scan_t* scan) {
    uint32_t frames_left = 1; /* the frame playing, or a filler */
    for (uint32_t call = scan->calls_finished; call != scan->calls_queued; call++) {
        frames_left += (uint32_t)scan->slot_repeats[call % SQUID_SCAN_QUEUE_SLOTS];
    }
    uint32_t nominal_ms = (uint32_t)(((uint64_t)scan->timing.frame_us * frames_left) / 1000u);
    TickType_t timeout = pdMS_TO_TICKS(2u * nominal_ms + SCAN_TIMEOUT_MARGIN_MS);
    if (xSemaphoreTake(scan->progress, timeout) == pdTRUE) return SQUID_OK;
    ESP_LOGE(TAG, "scan stalled: %u calls pending, %u frames into the stream",
             (unsigned)pending_calls(scan), (unsigned)scan->stream_frames);
    abort_stream(scan);
    return SQUID_ERR_TIMING;
}

/*
 * Starts the hardware on the oldest queued call (calls_finished: when the
 * stream is stopped, every call before it has been scanned).
 */
static void start_stream(squid_scan_t* scan) {
    uint32_t call = scan->calls_finished;
    lcd_cam_dev_t* lcd_device = scan->lcd.dev;
    lcd_ll_stop(lcd_device);
    gdma_reset(scan->dma_channel);
    lcd_ll_fifo_reset(lcd_device);
    lcd_ll_clear_interrupt_status(lcd_device, UINT32_MAX);
    xSemaphoreTake(scan->progress, 0); /* drop a stale signal, if any */

    const frame_list_t* first_list = &scan->slot_lists[call % SQUID_SCAN_QUEUE_SLOTS];
    scan->next_call = call + 1;
    scan->calls_finished_at_frame_end = call;
    scan->playing_hold = false;
    scan->playing_repeats_started = 1;
    scan->resume_repeats_started = 0;
    scan->playing_list = first_list;
    scan->end_requested = false;
    scan->stop_at_frame_end = false;
    scan->decisions = 0;
    scan->stream_frames = 0;
    scan->shortest_frame_us = UINT32_MAX;
    scan->longest_frame_us = 0;
    scan->stream_running = true;
    lcd_ll_enable_auto_next_frame(lcd_device, true);

    gdma_start(scan->dma_channel, first_list->head);
    esp_rom_delay_us(1); /* let the DMA reach the LCD FIFO, as esp_lcd does */
    park_gate_clock(scan);
    connect_gate_clock(scan);
    lcd_ll_start(lcd_device); /* also loads the settings (update bit) */
}

squid_err_t squid_scan_queue_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                               int repeat_count) {
    if (!scan || !rows || repeat_count < 1) return SQUID_ERR_ARG;
    if (row_count != scan->config.panel->height) return SQUID_ERR_ARG;
    for (int row = 0; row < row_count; row++) {
        if (!rows[row] || ((uintptr_t)rows[row] & (ROW_ADDRESS_ALIGNMENT - 1))) return SQUID_ERR_ARG;
    }
    int64_t queue_start_us = esp_timer_get_time();
    while (pending_calls(scan) >= SQUID_SCAN_QUEUE_SLOTS) {
        start_stream_if_stopped(scan);
        squid_err_t wait_result = wait_for_progress(scan);
        if (wait_result != SQUID_OK) return wait_result;
    }
    int64_t prepare_start_us = esp_timer_get_time();

    /* The slot is free: its last call was scanned, and the stream never
     * links to a slot before the call in it is queued. */
    uint32_t call = scan->calls_queued;
    frame_list_t* frame_list = &scan->slot_lists[call % SQUID_SCAN_QUEUE_SLOTS];
    write_back_rows(scan, rows, row_count);
    mount_rows(scan, frame_list, rows, row_count);
    *frame_list->tail_next_link = scan->hold_list.head; /* until the stream chooses */
    scan->slot_repeats[call % SQUID_SCAN_QUEUE_SLOTS] = repeat_count;

    __atomic_store_n(&scan->calls_queued, call + 1, __ATOMIC_RELEASE);
    if (pending_calls(scan) >= SQUID_SCAN_QUEUE_SLOTS) start_stream_if_stopped(scan);
    int64_t queue_end_us = esp_timer_get_time();
    scan->stats.scans++;
    scan->stats.last_prepare_us = (uint32_t)(queue_end_us - prepare_start_us);
    scan->stats.last_scan_us = (uint32_t)(queue_end_us - queue_start_us);
    return SQUID_OK;
}

squid_err_t squid_scan_wait_until_pending(squid_scan_t* scan, int pending_calls_allowed) {
    if (!scan || pending_calls_allowed < 0) return SQUID_ERR_ARG;
    while (pending_calls(scan) > (uint32_t)pending_calls_allowed) {
        start_stream_if_stopped(scan);
        squid_err_t wait_result = wait_for_progress(scan);
        if (wait_result != SQUID_OK) return wait_result;
    }
    return SQUID_OK;
}

squid_err_t squid_scan_finish(squid_scan_t* scan) {
    if (!scan) return SQUID_ERR_ARG;
    start_stream_if_stopped(scan);
    if (!scan->stream_running) return SQUID_OK;
    __atomic_store_n(&scan->end_requested, true, __ATOMIC_RELEASE);
    while (scan->stream_running) {
        squid_err_t wait_result = wait_for_progress(scan);
        if (wait_result != SQUID_OK) return wait_result;
    }
    stop_scan_hardware(scan);
    squid_scan_stats_t* stats = &scan->stats;
    stats->streams++;
    stats->frames_scanned += scan->stream_frames;
    stats->underruns = scan->underruns;
    stats->late_frames = scan->late_frames;
    stats->missed_decisions = scan->missed_decisions;
    stats->late_decisions = scan->late_decisions;
    stats->last_stream_frames = scan->stream_frames;
    stats->last_stream_shortest_frame_us = scan->stream_frames > 1 ? scan->shortest_frame_us : 0;
    stats->last_stream_longest_frame_us = scan->longest_frame_us;
    stats->last_stream_average_frame_us =
        scan->stream_frames > 1
            ? (uint32_t)((scan->last_frame_end_us - scan->first_frame_end_us) / (scan->stream_frames - 1))
            : 0;
    return SQUID_OK;
}

squid_err_t squid_scan_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                         int repeat_count) {
    if (!scan || repeat_count < 1) return SQUID_ERR_ARG;
    /* freeink-style frame starts: each frame started on its own. */
    int frames_per_start = scan->config.gate_start_while_clock_high ? 1 : repeat_count;
    for (int done = 0; done < repeat_count; done += frames_per_start) {
        squid_err_t result = squid_scan_queue_frame(scan, rows, row_count, frames_per_start);
        if (result == SQUID_OK) result = squid_scan_finish(scan);
        if (result != SQUID_OK) return result;
    }
    return SQUID_OK;
}

/* squid_frame_sink_t adapters for squid_scan_sink(). */
static squid_err_t scan_sink_queue(void* context, const uint8_t* const* drive_rows, int row_count,
                                 int repeat_count) {
    return squid_scan_queue_frame(context, drive_rows, row_count, repeat_count);
}

static squid_err_t scan_sink_scan_synchronously(void* context, const uint8_t* const* drive_rows,
                                              int row_count, int repeat_count) {
    return squid_scan_frame(context, drive_rows, row_count, repeat_count);
}

static squid_err_t scan_sink_wait(void* context, int pending_calls_allowed) {
    return squid_scan_wait_until_pending(context, pending_calls_allowed);
}

static squid_err_t scan_sink_finish(void* context) {
    return squid_scan_finish(context);
}

squid_frame_sink_t squid_scan_sink(squid_scan_t* scan) {
    if (scan && scan->config.gate_start_while_clock_high) {
        /* That experiment starts every frame on its own: no stream. */
        return (squid_frame_sink_t){.context = scan, .scan_frame = scan_sink_scan_synchronously};
    }
    squid_frame_sink_t sink = {
        .context = scan,
        .scan_frame = scan_sink_queue,
        .wait_until_pending = scan_sink_wait,
        .finish = scan_sink_finish,
    };
    return sink;
}

/* ------------------------------------------------------------------------- */
/* Create / destroy                                                           */
/* ------------------------------------------------------------------------- */

/* Checks what this backend supports: an 8-bit bus, row and pin limits. */
static bool config_is_valid(const squid_scan_config_t* config) {
    const squid_panel_timing_t* panel = config->panel;
    if (!panel || panel->bus_width_bits != 8) return false; /* 16-bit not wired up yet */
    if (panel->lead_in_lines < 1 || panel->trailing_lines < 1) return false;
    if (panel->width % 16 != 0) return false; /* rows a multiple of 4 bytes */
    const squid_scan_pins_t* pins = &config->pins;
    int control_pins[] = {pins->pixel_clock_gpio, pins->latch_enable_gpio, pins->start_line_gpio,
                          pins->gate_start_gpio, pins->gate_clock_gpio};
    for (size_t index = 0; index < sizeof(control_pins) / sizeof(control_pins[0]); index++) {
        if (!GPIO_IS_VALID_OUTPUT_GPIO(control_pins[index])) return false;
    }
    for (int bit = 0; bit < panel->bus_width_bits; bit++) {
        if (!GPIO_IS_VALID_OUTPUT_GPIO(pins->data_gpios[bit])) return false;
    }
    return true;
}

squid_err_t squid_scan_create(const squid_scan_config_t* config, squid_scan_t** scan_out) {
    if (!config || !scan_out || !config_is_valid(config)) return SQUID_ERR_ARG;
    *scan_out = NULL;
    squid_scan_t* scan = heap_caps_calloc(1, sizeof(*scan), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!scan) return SQUID_ERR_NO_MEM;
    scan->config = *config;
    const squid_panel_timing_t* panel = config->panel;
    scan->row_bytes = (size_t)panel->width / 4u; /* 2 bits per pixel */
    scan->leading_hold_lines = panel->lead_in_lines - 1;
    scan->trailing_hold_lines = panel->trailing_lines - 1;
    scan->data_line_count = scan->leading_hold_lines + panel->height + scan->trailing_hold_lines;

    squid_err_t result = SQUID_ERR_NO_MEM;
    scan->progress = xSemaphoreCreateBinary();
    if (!scan->progress) goto failed;
    if ((result = start_lcd_clocks(scan)) != SQUID_OK) goto failed;
    if ((result = place_latch_in_line(scan)) != SQUID_OK) goto failed;
    configure_lcd_timing(scan);
    if ((result = create_dma(scan)) != SQUID_OK) goto failed;
    if ((result = create_gate_clock(scan)) != SQUID_OK) goto failed;
    if ((result = route_lcd_pins(scan)) != SQUID_OK) goto failed;
    if ((result = install_lcd_interrupt(scan)) != SQUID_OK) goto failed;

    ESP_LOGI(TAG, "scan ready: %u Hz pixel clock, %u clocks/line (%u ns), %u lines, %u us/frame",
             (unsigned)scan->timing.pixel_clock_hz, (unsigned)scan->timing.line_clocks,
             (unsigned)scan->timing.line_ns, (unsigned)scan->timing.frame_lines,
             (unsigned)scan->timing.frame_us);
    *scan_out = scan;
    return SQUID_OK;

failed:
    squid_scan_destroy(scan);
    return result;
}

void squid_scan_destroy(squid_scan_t* scan) {
    if (!scan) return;
    if (scan->stream_running) squid_scan_finish(scan);
    if (scan->lcd_interrupt) {
        esp_intr_disable(scan->lcd_interrupt);
        esp_intr_free(scan->lcd_interrupt);
    }
    if (scan->lcd.dev) {
        lcd_ll_stop(scan->lcd.dev);
        lcd_ll_enable_trans_buffer(scan->lcd.dev, false);
    }
    if (scan->dma_channel) {
        gdma_stop(scan->dma_channel);
        gdma_disconnect(scan->dma_channel);
        gdma_del_channel(scan->dma_channel);
    }
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS; slot++) {
        if (scan->slot_lists[slot].list) gdma_del_link_list(scan->slot_lists[slot].list);
    }
    if (scan->hold_list.list) gdma_del_link_list(scan->hold_list.list);
    if (scan->gate_clock_signal) disconnect_gate_clock(scan);
    if (scan->gate_clock_timer_enabled) {
        mcpwm_timer_start_stop(scan->gate_clock_timer, MCPWM_TIMER_STOP_EMPTY);
        mcpwm_timer_disable(scan->gate_clock_timer);
    }
    if (scan->gate_clock_timer) {
        mcpwm_timer_set_phase_on_sync(scan->gate_clock_timer,
                                      &(mcpwm_timer_sync_phase_config_t){.sync_src = NULL});
    }
    if (scan->line_start_sync) mcpwm_del_sync_src(scan->line_start_sync);
    if (scan->parking_sync) mcpwm_del_sync_src(scan->parking_sync);
    if (scan->gate_clock_generator) mcpwm_del_generator(scan->gate_clock_generator);
    if (scan->gate_clock_rise_comparator) mcpwm_del_comparator(scan->gate_clock_rise_comparator);
    if (scan->gate_clock_fall_comparator) mcpwm_del_comparator(scan->gate_clock_fall_comparator);
    if (scan->gate_clock_operator) mcpwm_del_operator(scan->gate_clock_operator);
    if (scan->gate_clock_timer) mcpwm_del_timer(scan->gate_clock_timer);
    if (scan->lcd_clock_source_enabled) esp_clk_tree_enable_src((soc_module_clk_t)LCD_CLK_SRC_DEFAULT, false);
    if (scan->lcd.dev) {
        PERIPH_RCC_ATOMIC() { lcd_ll_enable_clock(scan->lcd.dev, false); }
    }
    if (scan->lcd_core_clock_source_enabled) {
        esp_clk_tree_enable_src((soc_module_clk_t)LCD_CORE_CLK_SRC_DEFAULT, false);
    }
    if (scan->lcd_bus_clock_acquired) {
        PERIPH_RCC_RELEASE_ATOMIC(soc_lcd_rgb_signals[LCD_PANEL_ID].module, reference_count) {
            if (reference_count == 0) lcd_ll_enable_bus_clock(LCD_PANEL_ID, false);
        }
    }
    if (scan->progress) vSemaphoreDelete(scan->progress);
    heap_caps_free(scan->hold_row);
    heap_caps_free(scan);
}

const squid_scan_timing_t* squid_scan_get_timing(const squid_scan_t* scan) {
    return scan ? &scan->timing : NULL;
}

void squid_scan_get_stats(const squid_scan_t* scan, squid_scan_stats_t* stats_out) {
    if (scan && stats_out) *stats_out = scan->stats;
}

#else /* not ESP32-S31 */

/* Stubs: the scan backend is not implemented for this target yet. */

squid_err_t squid_scan_create(const squid_scan_config_t* config, squid_scan_t** scan_out) {
    (void)config;
    if (scan_out) *scan_out = NULL;
    return SQUID_ERR_ARG;
}

void squid_scan_destroy(squid_scan_t* scan) { (void)scan; }

const squid_scan_timing_t* squid_scan_get_timing(const squid_scan_t* scan) {
    (void)scan;
    return NULL;
}

squid_err_t squid_scan_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                         int repeat_count) {
    (void)scan;
    (void)rows;
    (void)row_count;
    (void)repeat_count;
    return SQUID_ERR_ARG;
}

squid_err_t squid_scan_queue_frame(squid_scan_t* scan, const uint8_t* const* rows, int row_count,
                               int repeat_count) {
    return squid_scan_frame(scan, rows, row_count, repeat_count);
}

squid_err_t squid_scan_wait_until_pending(squid_scan_t* scan, int pending_calls_allowed) {
    (void)scan;
    (void)pending_calls_allowed;
    return SQUID_ERR_ARG;
}

squid_err_t squid_scan_finish(squid_scan_t* scan) {
    (void)scan;
    return SQUID_ERR_ARG;
}

/* Sink for targets without this backend; squid_scan_frame reports the error. */
static squid_err_t unsupported_scan_sink(void* context, const uint8_t* const* drive_rows,
                                       int row_count, int repeat_count) {
    return squid_scan_frame(context, drive_rows, row_count, repeat_count);
}

squid_frame_sink_t squid_scan_sink(squid_scan_t* scan) {
    squid_frame_sink_t sink = {.context = scan, .scan_frame = unsupported_scan_sink};
    return sink;
}

void squid_scan_get_stats(const squid_scan_t* scan, squid_scan_stats_t* stats_out) {
    (void)scan;
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
}

#endif
