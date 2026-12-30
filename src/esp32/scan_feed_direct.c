/*
 * SQUID: the scan backend's feed for the ESP32-S31. The DMA reads the rows of a
 * frame where the engine rendered them, also in PSRAM: a list item per line
 * points at them, and one interrupt per frame links the next list. No row is
 * copied. Interface: scan_internal.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S31

#include <string.h>

#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_private/gdma_link.h"
#include "hal/axi_dma_ll.h"
#include "hal/gdma_ll.h"
#include "hal/lcd_ll.h"
#include "scan_internal.h"

static const char* TAG = "squid";

/* DMA list items on the AXI GDMA are 8-byte aligned (as in esp_lcd). */
#define DMA_LIST_ITEM_ALIGNMENT 8

/*
 * The all-hold list does not need an item per line: LCD_CAM cuts lines by its
 * own timing, not by DMA items, so one item may carry several rows of zeros.
 * Its items each read a block of this many zero rows (fewer if a block would
 * not fit in one item).
 */
#define HOLD_BLOCK_MAX_ROWS 8
#define DMA_ITEM_MAX_BYTES 4032 /* below the GDMA item limit of 4095, a multiple of 64 */

/* Burst length the DMA reads row data with. Rows are multiples of 16 bytes. */
#define DMA_BURST_BYTES 16

/* Cache write-back is grouped into at most this many address ranges per frame. */
#define MAX_WRITE_BACK_RANGES 4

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
 * into the items: no mount table in internal RAM and no per-item checks per
 * frame. Checked at create like the link.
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
    uintptr_t decision_item;           /* item carrying the EOF mark: the DMA is at it or
                                          past it when the decision point runs in time */
    uintptr_t late_from_item;          /* a decision is too late once the DMA has
                                          fetched this item or a later one */
} frame_list_t;

struct squid_scan_feed {
    /* One list per queue slot, and one of all-hold lines that fills the stream
     * when no frame is queued in time. */
    frame_list_t slot_lists[SQUID_SCAN_QUEUE_SLOTS];
    frame_list_t hold_list;
    const frame_list_t* playing_list; /* list of the frame playing */
    uint32_t dma_channel_id;   /* for reading the DMA's position from the interrupt */
    uintptr_t dma_item_stride; /* bytes from one list item to the next (same in every list) */
    int decision_line;   /* list item carrying the EOF mark (DECISION_POINT_PERCENT_OF_ROWS) */
    int hold_block_rows; /* zero rows behind hold_row, read by each item of hold_list */
    uint8_t* hold_row;   /* hold_block_rows * row_bytes of zeros: every pixel holds */
};

/* ------------------------------------------------------------------------- */
/* Interrupts                                                                 */
/* ------------------------------------------------------------------------- */

/*
 * The stream's decision point, 90 % into every frame (a DMA EOF mark on that
 * line's list item). The DMA is reading the list of the frame playing and
 * will reach its end in about 1.25 ms; this links the list of the frame that
 * follows to it, unless it is already too late.
 */
static bool IRAM_ATTR on_decision_point(gdma_channel_handle_t channel, gdma_event_data_t* event,
                                        void* argument) {
    (void)channel;
    (void)event;
    squid_scan_t* scan = argument;
    if (!scan->stream_running || scan->stop_at_frame_end) return false;
    squid_scan_feed_t* feed = scan->feed;

    /*
     * Too late? Once the DMA has fetched one of the last items, it may have
     * read the last link already: the one the frame-end interrupt set to the
     * all-hold list. So a filler frame follows whatever is chosen now; book
     * it so. A call cut short by it resumes after the filler with the frames
     * it has left (the filler is a 0 V frame, as between runs).
     *
     * An item before the decision item means the same: the DMA went past the
     * end and is in the next frame. The address alone would not show that
     * when the all-hold list follows itself, as it does while fillers play.
     */
    uintptr_t fetched_item = axi_dma_ll_tx_get_prefetched_desc_addr(&AXI_DMA, feed->dma_channel_id);
    if (fetched_item < feed->playing_list->decision_item ||
        fetched_item >= feed->playing_list->late_from_item) {
        scan->late_decisions++;
        scan->late_frames++;
        if (squid_scan_repeats_left(scan)) {
            scan->resume_repeats_started = scan->playing_repeats_started;
            scan->next_call--;
        }
        scan->playing_hold = true;
        feed->playing_list = &feed->hold_list;
        scan->calls_finished_at_frame_end = scan->next_call;
        scan->decisions++;
        return false;
    }

    const frame_list_t* successor = &feed->hold_list;
    squid_scan_next_t next = squid_scan_choose_next_frame(scan);
    if (next == SQUID_SCAN_NEXT_REPEAT) {
        successor = feed->playing_list;
    } else if (next == SQUID_SCAN_NEXT_CALL) {
        successor = &feed->slot_lists[(scan->next_call - 1) % SQUID_SCAN_QUEUE_SLOTS];
    }
    *feed->playing_list->tail_next_link = successor->head;
    feed->playing_list = successor;
    /* Made in time, so it is the decision of the frame playing now. Counted from
     * the frames ended, because an earlier frame's interrupt may have been lost. */
    uint32_t decisions = scan->decisions + 1;
    uint32_t frames_started = scan->stream_frames + 1;
    scan->decisions = decisions > frames_started ? decisions : frames_started;
    return false;
}

/*
 * The frame now starting has not had its decision point yet. Its list's last
 * link is set to the all-hold list here, so that if that decision is missed
 * (the interrupt held off past the end of the list) the DMA plays a 0 V frame,
 * never a repeat of a drive frame or a stale slot. Slot lists are queued with
 * that link already; this covers a repeating list and the hold list itself.
 */
void IRAM_ATTR squid_scan_feed_on_frame_end(squid_scan_t* scan, uint32_t frames_ended) {
    const squid_scan_feed_t* feed = scan->feed;
    /* When the decision was missed, the all-hold list is playing, and its
     * link is still the one chosen when it last played. */
    bool decision_missed = scan->decisions < frames_ended;
    const frame_list_t* starting_list = decision_missed ? &feed->hold_list : feed->playing_list;
    if (scan->decisions <= frames_ended) {
        *starting_list->tail_next_link = feed->hold_list.head;
    }
}

void squid_scan_feed_start_lcd(squid_scan_t* scan) { lcd_ll_start(scan->lcd.dev); }

/* ------------------------------------------------------------------------- */
/* Create / destroy                                                           */
/* ------------------------------------------------------------------------- */

/*
 * Creates one DMA list with an item per mount and checks that ESP-IDF laid it
 * out as the stream expects: it writes links (and, in slot lists, row
 * addresses) straight into the items, so the tail must loop to the head, each
 * item must hold the buffer it was mounted with (one item per mount), and the
 * items must not sit behind a cache.
 */
static squid_err_t create_frame_list(gdma_buffer_mount_config_t* mounts, int mount_count,
                                     int decision_index, frame_list_t* frame_list_out) {
    mounts[decision_index].flags.mark_eof = true;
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
    frame_list_out->decision_item = gdma_link_get_item_addr(frame_list_out->list, decision_index);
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
squid_err_t squid_scan_feed_create(squid_scan_t* scan) {
    squid_scan_feed_t* feed = heap_caps_calloc(1, sizeof(*feed), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!feed) return SQUID_ERR_NO_MEM;
    scan->feed = feed;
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
    feed->dma_channel_id = (uint32_t)dma_channel_id;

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
    feed->hold_block_rows = (int)(DMA_ITEM_MAX_BYTES / scan->row_bytes);
    if (feed->hold_block_rows > HOLD_BLOCK_MAX_ROWS) feed->hold_block_rows = HOLD_BLOCK_MAX_ROWS;
    if (feed->hold_block_rows < 1) return SQUID_ERR_ARG; /* a row longer than one DMA item */
    size_t hold_block_bytes = (size_t)feed->hold_block_rows * scan->row_bytes;
    feed->hold_row = heap_caps_aligned_calloc(16, 1, hold_block_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    /* Only needed to build the lists: CPU-only, so PSRAM when there is some. */
    gdma_buffer_mount_config_t* line_mounts =
        heap_caps_calloc((size_t)scan->data_line_count, sizeof(*line_mounts), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!line_mounts) {
        line_mounts = heap_caps_calloc((size_t)scan->data_line_count, sizeof(*line_mounts),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!line_mounts || !feed->hold_row) {
        heap_caps_free(line_mounts);
        return SQUID_ERR_NO_MEM;
    }
    if (esp_cache_get_line_size_by_addr(feed->hold_row) > 0) {
        esp_cache_msync(feed->hold_row, hold_block_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }

    /* Slot lists: an item per line, every one on the first zero row until a
     * frame points its rows elsewhere. */
    feed->decision_line =
        scan->leading_hold_lines + scan->config.panel->height * DECISION_POINT_PERCENT_OF_ROWS / 100;
    for (int line = 0; line < scan->data_line_count; line++) {
        line_mounts[line].buffer = feed->hold_row;
        line_mounts[line].buffer_alignment = ROW_ADDRESS_ALIGNMENT;
        line_mounts[line].length = scan->row_bytes;
    }
    /* Mounted looping to its own head; the stream rewrites that link. */
    line_mounts[scan->data_line_count - 1].flags.mark_final = GDMA_FINAL_LINK_TO_HEAD;
    squid_err_t result = SQUID_OK;
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS && result == SQUID_OK; slot++) {
        result = create_frame_list(line_mounts, scan->data_line_count, feed->decision_line,
                                   &feed->slot_lists[slot]);
    }
    /* The stream writes each frame's row addresses into the slot lists'
     * items, so it relies on one item per line, evenly spaced, alike in every
     * slot list. */
    if (result == SQUID_OK) {
        feed->dma_item_stride = gdma_link_get_item_addr(feed->slot_lists[0].list, 1) - feed->slot_lists[0].head;
    }
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS && result == SQUID_OK; slot++) {
        const frame_list_t* slot_list = &feed->slot_lists[slot];
        uintptr_t stride = gdma_link_get_item_addr(slot_list->list, 1) - slot_list->head;
        uintptr_t tail_item = gdma_link_get_item_addr(slot_list->list, -1);
        if (stride != feed->dma_item_stride ||
            tail_item != slot_list->head + stride * (uintptr_t)(scan->data_line_count - 1)) {
            ESP_LOGE(TAG, "DMA list items are not evenly spaced");
            result = SQUID_ERR_STATE;
        }
    }

    /* The all-hold list: the same lines, in blocks. Its EOF mark ends the last
     * block that ends at or before the slot lists' decision line, so the
     * decision never comes later in a hold frame than in a real one. */
    if (result == SQUID_OK) {
        int block_count = (scan->data_line_count + feed->hold_block_rows - 1) / feed->hold_block_rows;
        int decision_block = (feed->decision_line + 1) / feed->hold_block_rows - 1;
        if (decision_block < 0) decision_block = 0;
        memset(line_mounts, 0, sizeof(*line_mounts) * (size_t)block_count);
        for (int block = 0; block < block_count; block++) {
            int rows_left = scan->data_line_count - block * feed->hold_block_rows;
            int rows = rows_left < feed->hold_block_rows ? rows_left : feed->hold_block_rows;
            line_mounts[block].buffer = feed->hold_row;
            line_mounts[block].buffer_alignment = ROW_ADDRESS_ALIGNMENT;
            line_mounts[block].length = (size_t)rows * scan->row_bytes;
        }
        line_mounts[block_count - 1].flags.mark_final = GDMA_FINAL_LINK_TO_HEAD;
        result = create_frame_list(line_mounts, block_count, decision_block, &feed->hold_list);
    }
    heap_caps_free(line_mounts);
    if (result != SQUID_OK) return result;

    gdma_tx_event_callbacks_t callbacks = {.on_trans_eof = on_decision_point};
    RETURN_ON_ESP_ERROR(gdma_register_tx_event_callbacks(scan->dma_channel, &callbacks, scan),
                        "register DMA decision-point callback");
    return SQUID_OK;
}

void squid_scan_feed_destroy(squid_scan_t* scan) {
    squid_scan_feed_t* feed = scan->feed;
    if (!feed) return;
    for (int slot = 0; slot < SQUID_SCAN_QUEUE_SLOTS; slot++) {
        if (feed->slot_lists[slot].list) gdma_del_link_list(feed->slot_lists[slot].list);
    }
    if (feed->hold_list.list) gdma_del_link_list(feed->hold_list.list);
    heap_caps_free(feed->hold_row);
    heap_caps_free(feed);
    scan->feed = NULL;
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
    const squid_scan_feed_t* feed = scan->feed;
    uintptr_t buffer_field =
        frame_list->head + feed->dma_item_stride * (uintptr_t)scan->leading_hold_lines + DMA_ITEM_BUFFER_OFFSET;
    for (int row = 0; row < row_count; row++) {
        *(volatile uintptr_t*)buffer_field = (uintptr_t)rows[row];
        buffer_field += feed->dma_item_stride;
    }
}

void squid_scan_feed_set_rows(squid_scan_t* scan, int slot, const uint8_t* const* rows, int row_count) {
    squid_scan_feed_t* feed = scan->feed;
    frame_list_t* frame_list = &feed->slot_lists[slot];
    write_back_rows(scan, rows, row_count);
    mount_rows(scan, frame_list, rows, row_count);
    *frame_list->tail_next_link = feed->hold_list.head; /* until the stream chooses */
}

uintptr_t squid_scan_feed_prepare(squid_scan_t* scan, int slot) {
    squid_scan_feed_t* feed = scan->feed;
    feed->playing_list = &feed->slot_lists[slot];
    return feed->playing_list->head;
}

#endif
