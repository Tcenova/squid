/*
 * SQUID: the scan backend's feed for the ESP32-S3. The rows of a frame go
 * through a ring of three blocks in internal RAM: the DMA reads the blocks in
 * turn, and an interrupt at the end of each one refills it with the rows that
 * come two blocks later. The blocks go on from one frame to the next, so a
 * block may hold the end of one and the start of the other. Interface:
 * scan_internal.h.
 *
 * Why not straight from PSRAM, as on the ESP32-S31: the S3's LCD_CAM has no
 * transfer buffer, only a small FIFO, and PSRAM shares its bus with the flash.
 * With both busy the FIFO ran empty at 20 MHz, which the S3 does not report,
 * and the rest of the image was shifted.
 *
 * What the interrupt has to live with:
 *   - Flash writes switch the cache off, and with it PSRAM. A block whose rows
 *     cannot be read holds, and the frame is scanned again for the rows left
 *     out (frame_pass.h).
 *   - Interrupts can be held up. One that comes a block late catches up. Later
 *     than that the DMA has read old rows: the rest of the stream holds, and
 *     the stream fails (give_up_rows; bounce_ring.h is how it is noticed).
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S3

#include <string.h>

#include "bounce_ring.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "frame_pass.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/dma_types.h"
#include "hal/gdma_ll.h"
#include "hal/lcd_ll.h"
#include "scan_chip.h"
#include "scan_internal.h"
#include "soc/gdma_struct.h"

#if CONFIG_FREERTOS_SMP
#error "rows_stay_readable() needs ESP-IDF's own FreeRTOS: the SMP one does not suspend the scheduler for flash writes"
#endif

static const char* TAG = "squid";

/*
 * Blocks in the ring, and the most lines one holds. A refill may come as late
 * as the time the DMA needs for the blocks in between: with three blocks of 16
 * lines of 960 pixels at 20 MHz, one block is about 350 us, and a refill is
 * too late about 690 us after its block ended.
 */
#define BLOCK_COUNT 3
#define BLOCK_MAX_LINES 16
#define DMA_ITEM_MAX_BYTES 4032 /* below the GDMA item limit of 4095, a multiple of 64 */

/* Burst length the DMA reads the blocks with. */
#define DMA_BURST_BYTES 32

/* Everything here is in internal RAM: the interrupt runs with the cache off. */
struct squid_scan_feed {
    /* One per block, linked in a ring, and never written while the DMA runs: it
     * reads an item about a block before the rows. Items that got a new length
     * with each refill were once a block late, and the image was shifted. */
    dma_descriptor_t* items;
    uint8_t* blocks[BLOCK_COUNT];
    const uint8_t** row_tables;          /* row addresses: a table of panel_rows per queue slot */
    int panel_rows;                      /* the panel description itself may be in flash */
    int block_lines;
    uint32_t dma_channel_id;             /* for reading the DMA's position from the interrupt */
    portMUX_TYPE start_lock;             /* held while the LCD is started */

    /* Written while the stream is started, then only by the interrupts. */
    squid_bounce_ring_t ring;
    squid_frame_pass_t pass;             /* over the frame being fed */
    const uint8_t* const* playing_rows;  /* the table of that frame */
    int next_line;                       /* its line that is filled in next */
    bool holding;                        /* no frame follows: the rest of the ring is holds */
    bool refilling;                      /* the refill interrupt runs: hands off the rest */
    volatile bool rows_given_up;         /* a refill came too late: holds until the stream ends */
    BaseType_t task_woken;               /* by the refill interrupt running */
};

/* ------------------------------------------------------------------------- */
/* Interrupts                                                                 */
/* ------------------------------------------------------------------------- */

/* The compiler may make calls of memset and memcpy from these loops. On this
 * chip both are in ROM, which can be read while the cache is off. */
FORCE_INLINE_ATTR void clear_words(uint32_t* destination, size_t word_count) {
    for (size_t word = 0; word < word_count; word++) destination[word] = 0;
}

FORCE_INLINE_ATTR void copy_words(uint32_t* destination, const uint32_t* source, size_t word_count) {
    for (size_t word = 0; word < word_count; word++) destination[word] = source[word];
}

/*
 * Whether rows in PSRAM can be read until the caller returns, from a task or an
 * interrupt. ESP-IDF suspends the scheduler on both cores before it switches
 * the cache off for a flash operation (spi_flash/cache_utils.c). So a suspended
 * scheduler means that the cache is off or may go off. While it is not
 * suspended on this core, an operation begun on the other core waits for a
 * task here, which cannot run before an interrupt returns.
 *
 * Asking whether the cache is on would miss that case: it could go off in the
 * middle of the copy.
 */
FORCE_INLINE_ATTR bool rows_stay_readable(const squid_scan_t* scan) {
    return !scan->config.rows_may_be_in_external_memory || xTaskGetSchedulerState() != taskSCHEDULER_SUSPENDED;
}

/* The next frame to feed: the one the queue gives after the one just fed. */
FORCE_INLINE_ATTR void begin_next_frame(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    squid_scan_choose_next_frame(scan);
    scan->decisions++;
    feed->holding = scan->stop_at_frame_end;
    int slot = (int)((scan->next_call - 1) % SQUID_SCAN_QUEUE_SLOTS);
    feed->playing_rows = &feed->row_tables[slot * feed->panel_rows];
    squid_frame_pass_begin(&feed->pass);
}

/* The row to drive in the next line, or NULL: the line holds. */
FORCE_INLINE_ATTR const uint8_t* get_row_to_drive(squid_scan_t* scan, bool readable) {
    squid_scan_feed_t* feed = scan->feed;
    int row = feed->next_line - scan->leading_hold_lines;
    if (scan->playing_hold || row < 0 || row >= feed->panel_rows) return NULL;
    return squid_frame_pass_drives(&feed->pass, row, readable) ? feed->playing_rows[row] : NULL;
}

/* After the last line of a frame the next one is chosen. The ring is at most
 * three blocks ahead of the panel, so the frame is still playing. */
FORCE_INLINE_ATTR void go_to_next_line(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    if (++feed->next_line < scan->data_line_count) return;
    feed->next_line = 0;
    if (squid_frame_pass_end(&feed->pass)) {
        scan->repeated_frames++;
        scan->decisions++;
        /* So that a task waiting for this frame does not take it for a stall. */
        xSemaphoreGiveFromISR(scan->progress, &feed->task_woken);
    } else {
        begin_next_frame(scan);
    }
}

/* Fills a block with the lines that follow the last one filled. */
static void IRAM_ATTR fill_block(squid_scan_t* scan, int block) {
    squid_scan_feed_t* feed = scan->feed;
    uint32_t* destination = (uint32_t*)feed->blocks[block];
    size_t row_words = scan->row_bytes / sizeof(uint32_t);
    bool readable = rows_stay_readable(scan);
    for (int line = 0; line < feed->block_lines; line++, destination += row_words) {
        const uint8_t* row = feed->holding ? NULL : get_row_to_drive(scan, readable);
        if (row) {
            copy_words(destination, (const uint32_t*)row, row_words);
        } else {
            clear_words(destination, row_words);
        }
        if (!feed->holding) go_to_next_line(scan);
    }
}

/*
 * Without rows the choice of the next frame is all that is left to do, once per
 * frame, for the queue to go on and the stream to end as usual. The frame end
 * makes it at the start of a frame and publishes it at once, so a call counts
 * as finished a frame early. No row is read any more, so that does no harm.
 */
FORCE_INLINE_ATTR void choose_next_hold(squid_scan_t* scan) {
    if (scan->decisions > scan->stream_frames) return; /* the frame playing has its choice */
    squid_scan_choose_next_frame(scan);
    /* Not one more: the other interrupt may have ended a frame meanwhile. */
    scan->decisions = scan->stream_frames + 1;
}

/*
 * The DMA read a block before it was refilled: the panel got the rows of
 * another part of the frame, and which line the DMA is at is not known any
 * more. So nothing is driven from here on. The stream goes on with holds, which
 * also takes the drive voltage off every pixel, and what is queued passes
 * without being driven. It is counted as an underrun, and the stream fails.
 */
static void IRAM_ATTR give_up_rows(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    scan->underruns++;
    feed->holding = true;
    for (int block = 0; block < BLOCK_COUNT; block++) fill_block(scan, block);
    choose_next_hold(scan);
    feed->rows_given_up = true; /* last: from now on the frame end chooses */
}

/* The block the DMA finished last. From the register, not from the event: more
 * blocks may have ended since the interrupt was raised. */
FORCE_INLINE_ATTR int get_last_ended_block(const squid_scan_feed_t* feed) {
    uintptr_t item = GDMA.channel[feed->dma_channel_id].out.eof_des_addr;
    return (int)((item - (uintptr_t)feed->items) / sizeof(*feed->items));
}

/*
 * Refills the blocks that ended: one, or several when the interrupt was held
 * up. Whether a refill came too late is asked before the first one and after
 * each, since the DMA goes on meanwhile.
 */
FORCE_INLINE_ATTR void refill_ended_blocks(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    squid_bounce_ring_t* ring = &feed->ring;
    uint32_t now_us = (uint32_t)esp_timer_get_time();
    int ended = squid_bounce_ring_count_ended(ring, get_last_ended_block(feed), now_us);
    if (ended == 0) return;

    uint32_t gap_us = now_us - ring->last_look_us;
    if (!feed->holding && gap_us > scan->longest_refill_gap_us) scan->longest_refill_gap_us = gap_us;
    int ended_now = ended;
    for (int index = 0; index < ended && index < BLOCK_COUNT; index++) {
        /* Old holds do no harm, so after the last frame it may be late. */
        if (!feed->holding && squid_bounce_ring_is_overtaken(ring, index, ended_now)) {
            give_up_rows(scan);
            return;
        }
        bool had_rows = !feed->holding;
        fill_block(scan, (ring->next_block + index) % BLOCK_COUNT);
        ended_now = squid_bounce_ring_count_ended(ring, get_last_ended_block(feed), (uint32_t)esp_timer_get_time());
        if (had_rows && squid_bounce_ring_is_overtaken(ring, index, ended_now)) {
            give_up_rows(scan);
            return;
        }
    }
    squid_bounce_ring_advance(ring, ended, now_us);
}

/* The end of a block. `refilling` is set before the stream is looked at, see
 * wait_for_last_refill(). */
static bool IRAM_ATTR on_block_end(gdma_channel_handle_t channel, gdma_event_data_t* event, void* argument) {
    (void)channel;
    (void)event;
    squid_scan_t* scan = argument;
    squid_scan_feed_t* feed = scan->feed;
    __atomic_store_n(&feed->refilling, true, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    feed->task_woken = pdFALSE;
    if (scan->stream_running && !feed->rows_given_up) refill_ended_blocks(scan);
    bool task_woken = feed->task_woken == pdTRUE;
    __atomic_store_n(&feed->refilling, false, __ATOMIC_RELEASE);
    return task_woken;
}

/* The refills choose the next frame, as long as there are any. */
void IRAM_ATTR squid_scan_feed_on_frame_end(squid_scan_t* scan, uint32_t frames_ended) {
    (void)frames_ended;
    if (scan->feed->rows_given_up) choose_next_hold(scan);
}

/* ------------------------------------------------------------------------- */
/* Create / destroy                                                           */
/* ------------------------------------------------------------------------- */

/* The blocks, linked in a ring, and the row tables. */
static squid_err_t create_ring(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    feed->panel_rows = scan->config.panel->height;
    feed->block_lines = (int)(DMA_ITEM_MAX_BYTES / scan->row_bytes);
    if (feed->block_lines > BLOCK_MAX_LINES) feed->block_lines = BLOCK_MAX_LINES;
    if (feed->block_lines < SQUID_BOUNCE_RING_MIN_BLOCK_LINES) {
        ESP_LOGE(TAG, "rows of %u bytes are too long for the bounce ring", (unsigned)scan->row_bytes);
        return SQUID_ERR_ARG;
    }
    /* The first fill must not reach the end of the frame, where the next one is
     * chosen, and frame_pass.h has a bit for every row. */
    if (scan->data_line_count <= BLOCK_COUNT * feed->block_lines || feed->panel_rows > SQUID_FRAME_PASS_MAX_ROWS) {
        ESP_LOGE(TAG, "%d lines do not fit the bounce ring", scan->data_line_count);
        return SQUID_ERR_ARG;
    }
    feed->ring.block_count = BLOCK_COUNT;
    feed->ring.block_us = (uint32_t)feed->block_lines * scan->timing.line_ns / 1000u;

    feed->row_tables = heap_caps_calloc((size_t)SQUID_SCAN_QUEUE_SLOTS * (size_t)feed->panel_rows,
                                        sizeof(*feed->row_tables), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    feed->items = heap_caps_calloc(BLOCK_COUNT, sizeof(*feed->items), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!feed->row_tables || !feed->items) return SQUID_ERR_NO_MEM;
    size_t block_bytes = (size_t)feed->block_lines * scan->row_bytes;
    for (int block = 0; block < BLOCK_COUNT; block++) {
        feed->blocks[block] = heap_caps_aligned_calloc(16, 1, block_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (!feed->blocks[block]) return SQUID_ERR_NO_MEM;
        feed->items[block].buffer = feed->blocks[block];
        feed->items[block].next = &feed->items[(block + 1) % BLOCK_COUNT];
        feed->items[block].dw0.size = block_bytes;
        feed->items[block].dw0.length = block_bytes;
        feed->items[block].dw0.suc_eof = 1; /* an interrupt at the end of every block */
        feed->items[block].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
    }
    return SQUID_OK;
}

/* Allocates the AHB GDMA channel, connects it to LCD_CAM and builds the ring. */
squid_err_t squid_scan_feed_create(squid_scan_t* scan) {
    squid_scan_feed_t* feed = heap_caps_calloc(1, sizeof(*feed), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!feed) return SQUID_ERR_NO_MEM;
    scan->feed = feed;
    portMUX_INITIALIZE(&feed->start_lock);
    RETURN_ON_ESP_ERROR(squid_chip_new_dma_channel(&scan->dma_channel), "allocate DMA channel");
    RETURN_ON_ESP_ERROR(gdma_connect(scan->dma_channel, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_LCD, 0)),
                        "connect DMA to LCD");
    /* Before the other channels of the chip's one GDMA, SPI displays and SD
     * cards among them: only this one has a deadline. */
    RETURN_ON_ESP_ERROR(gdma_set_priority(scan->dma_channel, GDMA_LL_CHANNEL_MAX_PRIORITY), "set DMA priority");
    int dma_group_id = -1;
    int dma_channel_id = -1;
    RETURN_ON_ESP_ERROR(gdma_get_group_channel_id(scan->dma_channel, &dma_group_id, &dma_channel_id),
                        "read DMA channel id");
    if (dma_group_id != 0 || dma_channel_id < 0) {
        ESP_LOGE(TAG, "unexpected DMA group %d channel %d", dma_group_id, dma_channel_id);
        return SQUID_ERR_STATE;
    }
    feed->dma_channel_id = (uint32_t)dma_channel_id;

    /* The items are used round after round: the hardware must neither check nor
     * clear their owner bits. */
    gdma_strategy_config_t strategy = {
        .owner_check = false,
        .auto_update_desc = false,
        .eof_till_data_popped = false,
    };
    RETURN_ON_ESP_ERROR(gdma_apply_strategy(scan->dma_channel, &strategy), "set DMA strategy");
    gdma_transfer_config_t transfer = {
        .max_data_burst_size = DMA_BURST_BYTES,
        .access_ext_mem = false, /* the blocks are in internal RAM */
    };
    RETURN_ON_ESP_ERROR(gdma_config_transfer(scan->dma_channel, &transfer), "configure DMA");

    squid_err_t result = create_ring(scan);
    if (result != SQUID_OK) return result;
    gdma_tx_event_callbacks_t callbacks = {.on_trans_eof = on_block_end};
    RETURN_ON_ESP_ERROR(gdma_register_tx_event_callbacks(scan->dma_channel, &callbacks, scan),
                        "register DMA block-end callback");
    return SQUID_OK;
}

void squid_scan_feed_destroy(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    if (!feed) return;
    for (int block = 0; block < BLOCK_COUNT; block++) heap_caps_free(feed->blocks[block]);
    heap_caps_free(feed->items);
    heap_caps_free(feed->row_tables);
    heap_caps_free(feed);
    scan->feed = NULL;
}

/* ------------------------------------------------------------------------- */
/* Per-frame work                                                             */
/* ------------------------------------------------------------------------- */

/* Only the addresses are copied. No cache write-back: the refill reads the rows
 * through the cache they were rendered into. */
void squid_scan_feed_set_rows(squid_scan_t* scan, int slot, const uint8_t* const* rows, int row_count) {
    squid_scan_feed_t* feed = scan->feed;
    memcpy(&feed->row_tables[slot * feed->panel_rows], rows, (size_t)row_count * sizeof(*rows));
}

/*
 * The LCD interrupt ends a stream. If it can interrupt the refill, or runs on
 * the other core, the next stream may be set up while a refill of the last one
 * is still running. That one would then fill a block of the new stream and move
 * its ring on, and the image would be shifted with nothing to report it. The
 * DMA is stopped here, so no other refill begins.
 */
static void wait_for_last_refill(squid_scan_feed_t* feed) {
    gdma_ll_tx_clear_interrupt_status(&GDMA, feed->dma_channel_id, UINT32_MAX);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (__atomic_load_n(&feed->refilling, __ATOMIC_ACQUIRE)) {
    }
}

/* Fills the whole ring with the beginning of the slot's frame. */
uintptr_t squid_scan_feed_prepare(squid_scan_t* scan, int slot) {
    squid_scan_feed_t* feed = scan->feed;
    /* As esp_lcd does before each start on this chip. */
    lcd_ll_reset(scan->lcd.dev);
    lcd_ll_fifo_reset(scan->lcd.dev);
    wait_for_last_refill(feed);
    feed->playing_rows = &feed->row_tables[slot * feed->panel_rows];
    feed->next_line = 0;
    feed->holding = false;
    feed->rows_given_up = false;
    squid_frame_pass_begin(&feed->pass);
    for (int block = 0; block < BLOCK_COUNT; block++) fill_block(scan, block);
    return (uintptr_t)&feed->items[0];
}

/* Nothing may come between the time and the start, no interrupt and no wait for
 * the flash: the ring is counted from it, and half a millisecond more makes the
 * first refill look a round late. */
void IRAM_ATTR squid_scan_feed_start_lcd(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    portENTER_CRITICAL(&feed->start_lock);
    squid_bounce_ring_start(&feed->ring, (uint32_t)esp_timer_get_time());
    lcd_ll_start(scan->lcd.dev);
    portEXIT_CRITICAL(&feed->start_lock);
}

#endif
