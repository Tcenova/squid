/*
 * squid on-target frame and update benchmark.
 *
 * Measures what the kernel numbers alone do not show: the cost of whole
 * frames and whole updates when the large buffers live where they will live
 * in a real firmware (PSRAM), compared with fast internal RAM.
 *
 *   - Render one full frame (every row, 1216 x 684) with each kernel, with
 *     the input and output buffers in internal RAM or in PSRAM.
 *   - Run whole engine updates (frames go to a sink that discards them),
 *     with all engine buffers in PSRAM, with and without the transition
 *     buffer, for typical scenarios.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "esp_async_memcpy.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "squid/squid_dma_copier.h"
#include "squid/squid_engine.h"
#include "kernels.h"
#include "squid/squid_pixels.h"
#include "squid/squid_metalio_waveforms.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#define PANEL_WIDTH 1216
#define PANEL_HEIGHT 684
#define IMAGE_BYTES ((size_t)PANEL_WIDTH / 2 * PANEL_HEIGHT)
#define TRANSITION_BYTES ((size_t)PANEL_WIDTH * PANEL_HEIGHT)
#define FRAME_BYTES ((size_t)PANEL_WIDTH / 4 * PANEL_HEIGHT)

static uint32_t random_state = 88172645u;
static uint32_t next_random(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static void* allocate(size_t size, uint32_t capabilities) {
    void* memory = heap_caps_aligned_alloc(16, size, capabilities | MALLOC_CAP_8BIT);
    if (!memory) printf("allocation of %u bytes failed\n", (unsigned)size);
    return memory;
}

static void fill_random(uint8_t* buffer, size_t size) {
    for (size_t byte_index = 0; byte_index < size; byte_index++) {
        buffer[byte_index] = (uint8_t)next_random();
    }
}

/* ---- full frames ---- */

typedef enum {
    FRAME_KERNEL_DIRECT,
    FRAME_KERNEL_TRANSITIONS_SCALAR,
    FRAME_KERNEL_TRANSITIONS_VECTOR,
    FRAME_KERNEL_COUNT,
} frame_kernel_t;

static const char* const frame_kernel_names[FRAME_KERNEL_COUNT] = {
    "direct (C)", "transitions (C)", "transitions (PIE)"};

/* Microseconds to render all rows of one frame with one kernel. */
static int64_t time_full_frame(frame_kernel_t kernel, const squid_phase_tables_t* tables,
                               const uint8_t* target_image, const uint8_t* glass_image,
                               const uint8_t* transitions, uint8_t* frame) {
    const int image_row_bytes = PANEL_WIDTH / 2;
    const int drive_row_bytes = PANEL_WIDTH / 4;
    int64_t start = esp_timer_get_time();
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        uint8_t* drive_row = frame + (size_t)row * drive_row_bytes;
        switch (kernel) {
            case FRAME_KERNEL_DIRECT:
                squid_render_drive_row_fast(tables, target_image + (size_t)row * image_row_bytes,
                                          glass_image + (size_t)row * image_row_bytes, drive_row,
                                          PANEL_WIDTH);
                break;
            case FRAME_KERNEL_TRANSITIONS_SCALAR:
                squid_render_transitions_scalar(tables, transitions + (size_t)row * PANEL_WIDTH,
                                              drive_row, PANEL_WIDTH);
                break;
            case FRAME_KERNEL_TRANSITIONS_VECTOR:
                squid_render_transitions_vector(tables, transitions + (size_t)row * PANEL_WIDTH,
                                              drive_row, PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
                break;
            default:
                break;
        }
    }
    return esp_timer_get_time() - start;
}

static void measure_full_frames(const squid_phase_tables_t* tables, uint32_t capabilities,
                                const char* memory_name) {
    uint8_t* target_image = allocate(IMAGE_BYTES, capabilities);
    uint8_t* glass_image = allocate(IMAGE_BYTES, capabilities);
    uint8_t* transitions = allocate(TRANSITION_BYTES, capabilities);
    uint8_t* frame = allocate(FRAME_BYTES, capabilities);
    if (target_image && glass_image && transitions && frame) {
        fill_random(target_image, IMAGE_BYTES);
        fill_random(glass_image, IMAGE_BYTES);
        fill_random(transitions, TRANSITION_BYTES);
        printf("full frame, buffers in %-8s:", memory_name);
        for (int kernel = 0; kernel < FRAME_KERNEL_COUNT; kernel++) {
            time_full_frame((frame_kernel_t)kernel, tables, target_image, glass_image, transitions,
                            frame); /* warm-up */
            int64_t microseconds = time_full_frame((frame_kernel_t)kernel, tables, target_image,
                                                   glass_image, transitions, frame);
            printf("  %s %.2f ms", frame_kernel_names[kernel], microseconds / 1000.0);
        }
        printf("\n");
    }
    heap_caps_free(target_image);
    heap_caps_free(glass_image);
    heap_caps_free(transitions);
    heap_caps_free(frame);
}

/* ---- where the PSRAM time goes ---- */

/* Microseconds to read `size` bytes with 32-bit loads (sum, so the loads
 * are not optimized away). */
static int64_t time_read(const uint8_t* buffer, size_t size, uint32_t* sum_out) {
    const uint32_t* words = (const uint32_t*)buffer;
    size_t word_count = size / 4;
    uint32_t sum = 0;
    int64_t start = esp_timer_get_time();
    for (size_t word_index = 0; word_index < word_count; word_index += 4) {
        sum += words[word_index] + words[word_index + 1] + words[word_index + 2] +
               words[word_index + 3];
    }
    int64_t elapsed = esp_timer_get_time() - start;
    *sum_out += sum;
    return elapsed;
}

/* Microseconds to write `size` bytes with 32-bit stores. */
static int64_t time_write(uint8_t* buffer, size_t size) {
    volatile uint32_t* words = (volatile uint32_t*)buffer;
    size_t word_count = size / 4;
    int64_t start = esp_timer_get_time();
    for (size_t word_index = 0; word_index < word_count; word_index++) {
        words[word_index] = (uint32_t)word_index;
    }
    return esp_timer_get_time() - start;
}

/* Renders rows [first_row, end_row) with the PIE kernel. */
static void render_rows_vector(const squid_phase_tables_t* tables, const uint8_t* transitions,
                               uint8_t* frame, int first_row, int end_row) {
    for (int row = first_row; row < end_row; row++) {
        squid_render_transitions_vector(tables, transitions + (size_t)row * PANEL_WIDTH,
                                      frame + (size_t)row * (PANEL_WIDTH / 4),
                                      PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
    }
}

/* A helper task on the other core that renders the second half of the rows. */
typedef struct {
    const squid_phase_tables_t* tables;
    const uint8_t* transitions;
    uint8_t* frame;
    int first_row;
    int end_row;
    SemaphoreHandle_t start;
    SemaphoreHandle_t done;
} helper_job_t;

static void helper_task(void* argument) {
    helper_job_t* job = argument;
    for (;;) {
        xSemaphoreTake(job->start, portMAX_DELAY);
        render_rows_vector(job->tables, job->transitions, job->frame, job->first_row,
                           job->end_row);
        xSemaphoreGive(job->done);
    }
}

/* Microseconds for one full PIE frame split across both cores. */
static int64_t time_two_core_frame(helper_job_t* job, const squid_phase_tables_t* tables,
                                   const uint8_t* transitions, uint8_t* frame, int split_row) {
    job->tables = tables;
    job->transitions = transitions;
    job->frame = frame;
    job->first_row = split_row;
    job->end_row = PANEL_HEIGHT;
    int64_t start = esp_timer_get_time();
    xSemaphoreGive(job->start);
    render_rows_vector(tables, transitions, frame, 0, split_row);
    xSemaphoreTake(job->done, portMAX_DELAY);
    return esp_timer_get_time() - start;
}

/* ---- DMA copy from PSRAM into internal RAM ---- */

#define DMA_CHUNK_BYTES (16 * 1024)

static volatile int dma_chunks_done;

static bool on_dma_chunk_done(async_memcpy_handle_t handle, async_memcpy_event_t* event,
                              void* argument) {
    (void)handle;
    (void)event;
    (void)argument;
    dma_chunks_done++;
    return false;
}

/* Copies `size` bytes from PSRAM into a 2-chunk internal ring (the data is
 * thrown away: only the rate matters here) and returns the microseconds. */
static int64_t time_dma_copy(async_memcpy_handle_t copier, const uint8_t* source, size_t size,
                             uint8_t* internal_ring) {
    int chunk_count = (int)(size / DMA_CHUNK_BYTES);
    dma_chunks_done = 0;
    int64_t start = esp_timer_get_time();
    int chunks_queued = 0;
    while (dma_chunks_done < chunk_count) {
        /* Keep up to 4 chunks queued. */
        while (chunks_queued < chunk_count && chunks_queued - dma_chunks_done < 4) {
            esp_err_t result = esp_async_memcpy(
                copier, internal_ring + (chunks_queued % 2) * DMA_CHUNK_BYTES,
                (void*)(source + (size_t)chunks_queued * DMA_CHUNK_BYTES), DMA_CHUNK_BYTES,
                on_dma_chunk_done, NULL);
            if (result != ESP_OK) {
                printf("esp_async_memcpy failed: %s\n", esp_err_to_name(result));
                return -1;
            }
            chunks_queued++;
        }
    }
    return esp_timer_get_time() - start;
}

/*
 * Installs a DMA copier on one GDMA bus: 0 = AXI, 1 = AHB. The ESP32-S31's
 * AXI GDMA reaches PSRAM at full speed; the ESP32-S3 has only AHB GDMA, so
 * there AXI reports ESP_ERR_NOT_SUPPORTED.
 */
static esp_err_t install_copier_on_bus(int bus, const async_memcpy_config_t* config,
                                       async_memcpy_handle_t* copier_out) {
    if (bus == 1) return esp_async_memcpy_install_gdma_ahb(config, copier_out);
#if SOC_AXI_GDMA_SUPPORTED
    return esp_async_memcpy_install_gdma_axi(config, copier_out);
#else
    (void)config;
    (void)copier_out;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/* The fastest bus the chip has: AXI where there is one, else AHB. */
static esp_err_t install_fastest_copier(const async_memcpy_config_t* config,
                                        async_memcpy_handle_t* copier_out) {
#if SOC_AXI_GDMA_SUPPORTED
    return install_copier_on_bus(0, config, copier_out);
#else
    return install_copier_on_bus(1, config, copier_out);
#endif
}

static void measure_dma_copy(const uint8_t* source_psram) {
    uint8_t* internal_ring =
        heap_caps_aligned_alloc(64, 2 * DMA_CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!internal_ring) return;
    size_t size = TRANSITION_BYTES / DMA_CHUNK_BYTES * DMA_CHUNK_BYTES;
    for (int bus = 0; bus < 2; bus++) {
        async_memcpy_config_t config = ASYNC_MEMCPY_DEFAULT_CONFIG();
        config.backlog = 8;
        config.dma_burst_size = bus == 0 ? 64 : 32;
        async_memcpy_handle_t copier = NULL;
        esp_err_t result = install_copier_on_bus(bus, &config, &copier);
        if (result != ESP_OK) {
            printf("  DMA copy (%s): install failed: %s\n", bus == 0 ? "AXI" : "AHB",
                   esp_err_to_name(result));
            continue;
        }
        time_dma_copy(copier, source_psram, size, internal_ring); /* warm-up */
        int64_t microseconds = time_dma_copy(copier, source_psram, size, internal_ring);
        if (microseconds > 0) {
            printf("  DMA copy %u KB PSRAM -> internal (%s, burst %u): %.2f ms (%.0f MB/s)\n",
                   (unsigned)(size / 1024), bus == 0 ? "AXI" : "AHB",
                   (unsigned)config.dma_burst_size, microseconds / 1000.0,
                   size / (double)microseconds);
        }
        esp_async_memcpy_uninstall(copier);
    }
    heap_caps_free(internal_ring);
}

/* ---- prototype: DMA fetches transition bands while PIE renders ---- */

#define BAND_ROWS 12
#define BAND_BYTES ((size_t)BAND_ROWS * PANEL_WIDTH)
#define BAND_SLOTS 3

static volatile int bands_arrived;

static bool on_band_arrived(async_memcpy_handle_t handle, async_memcpy_event_t* event,
                            void* argument) {
    (void)handle;
    (void)event;
    (void)argument;
    bands_arrived++;
    return false;
}

/* Microseconds for one full PIE frame whose input rows reach internal RAM
 * by DMA, BAND_SLOTS bands ahead of the CPU. Returns -1 on a DMA error. */
static int64_t time_pipelined_frame(async_memcpy_handle_t copier, const squid_phase_tables_t* tables,
                                    const uint8_t* transitions_psram, uint8_t* band_ring,
                                    uint8_t* frame) {
    const int band_count = (PANEL_HEIGHT + BAND_ROWS - 1) / BAND_ROWS;
    bands_arrived = 0;
    int bands_requested = 0;
    int64_t start = esp_timer_get_time();
    for (int band = 0; band < band_count; band++) {
        /* Keep the ring full: request every band whose slot is free. */
        while (bands_requested < band_count && bands_requested < band + BAND_SLOTS) {
            int first_row = bands_requested * BAND_ROWS;
            int rows = PANEL_HEIGHT - first_row < BAND_ROWS ? PANEL_HEIGHT - first_row : BAND_ROWS;
            if (esp_async_memcpy(copier, band_ring + (bands_requested % BAND_SLOTS) * BAND_BYTES,
                                 (void*)(transitions_psram + (size_t)first_row * PANEL_WIDTH),
                                 (size_t)rows * PANEL_WIDTH, on_band_arrived, NULL) != ESP_OK) {
                return -1;
            }
            bands_requested++;
        }
        while (bands_arrived <= band) {
        }
        int first_row = band * BAND_ROWS;
        int rows = PANEL_HEIGHT - first_row < BAND_ROWS ? PANEL_HEIGHT - first_row : BAND_ROWS;
        const uint8_t* band_input = band_ring + (band % BAND_SLOTS) * BAND_BYTES;
        for (int row = 0; row < rows; row++) {
            squid_render_transitions_vector(tables, band_input + (size_t)row * PANEL_WIDTH,
                                          frame + (size_t)(first_row + row) * (PANEL_WIDTH / 4),
                                          PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
        }
    }
    return esp_timer_get_time() - start;
}

static volatile int bands_written;

static bool on_band_written(async_memcpy_handle_t handle, async_memcpy_event_t* event,
                            void* argument) {
    (void)handle;
    (void)event;
    (void)argument;
    bands_written++;
    return false;
}

#define OUTPUT_BAND_BYTES ((size_t)BAND_ROWS * (PANEL_WIDTH / 4))

/* As time_pipelined_frame, but the codes are rendered into an internal ring
 * and a second DMA channel writes them to the PSRAM frame: the CPU touches
 * internal RAM only. */
static int64_t time_dma_both_ways_frame(async_memcpy_handle_t reader, async_memcpy_handle_t writer,
                                        const squid_phase_tables_t* tables,
                                        const uint8_t* transitions_psram, uint8_t* band_ring,
                                        uint8_t* output_ring, uint8_t* frame_psram) {
    const int band_count = (PANEL_HEIGHT + BAND_ROWS - 1) / BAND_ROWS;
    bands_arrived = 0;
    bands_written = 0;
    int bands_requested = 0;
    int64_t start = esp_timer_get_time();
    for (int band = 0; band < band_count; band++) {
        while (bands_requested < band_count && bands_requested < band + BAND_SLOTS) {
            int first_row = bands_requested * BAND_ROWS;
            int rows = PANEL_HEIGHT - first_row < BAND_ROWS ? PANEL_HEIGHT - first_row : BAND_ROWS;
            if (esp_async_memcpy(reader, band_ring + (bands_requested % BAND_SLOTS) * BAND_BYTES,
                                 (void*)(transitions_psram + (size_t)first_row * PANEL_WIDTH),
                                 (size_t)rows * PANEL_WIDTH, on_band_arrived, NULL) != ESP_OK) {
                return -1;
            }
            bands_requested++;
        }
        while (bands_arrived <= band) {
        }
        /* The output slot was last used by band - BAND_SLOTS: wait until written. */
        while (bands_written < band - BAND_SLOTS + 1) {
        }
        int first_row = band * BAND_ROWS;
        int rows = PANEL_HEIGHT - first_row < BAND_ROWS ? PANEL_HEIGHT - first_row : BAND_ROWS;
        const uint8_t* band_input = band_ring + (band % BAND_SLOTS) * BAND_BYTES;
        uint8_t* band_output = output_ring + (band % BAND_SLOTS) * OUTPUT_BAND_BYTES;
        for (int row = 0; row < rows; row++) {
            squid_render_transitions_vector(tables, band_input + (size_t)row * PANEL_WIDTH,
                                          band_output + (size_t)row * (PANEL_WIDTH / 4),
                                          PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
        }
        if (esp_async_memcpy(writer, frame_psram + (size_t)first_row * (PANEL_WIDTH / 4),
                             band_output, (size_t)rows * (PANEL_WIDTH / 4), on_band_written,
                             NULL) != ESP_OK) {
            return -1;
        }
    }
    while (bands_written < band_count) {
    }
    return esp_timer_get_time() - start;
}

static void measure_pipelined_frames(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                     uint8_t* frame_psram, uint8_t* frame_internal) {
    uint8_t* band_ring = heap_caps_aligned_alloc(64, BAND_SLOTS * BAND_BYTES,
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    async_memcpy_config_t config = ASYNC_MEMCPY_DEFAULT_CONFIG();
    config.backlog = BAND_SLOTS + 1;
    config.dma_burst_size = 64;
    async_memcpy_handle_t copier = NULL;
    if (!band_ring || install_fastest_copier(&config, &copier) != ESP_OK) {
        printf("  pipelined: setup failed\n");
        heap_caps_free(band_ring);
        return;
    }
    int64_t to_psram = 0, to_internal = 0;
    for (int pass = 0; pass < 2; pass++) {
        to_psram = time_pipelined_frame(copier, tables, transitions, band_ring, frame_psram);
        to_internal = time_pipelined_frame(copier, tables, transitions, band_ring, frame_internal);
    }
    /* Same bytes as the plain kernel? */
    static uint8_t reference_row[PANEL_WIDTH / 4];
    int mismatched_rows = 0;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        squid_render_transitions_scalar(tables, transitions + (size_t)row * PANEL_WIDTH,
                                      reference_row, PANEL_WIDTH);
        if (memcmp(reference_row, frame_psram + (size_t)row * (PANEL_WIDTH / 4),
                   sizeof(reference_row)) != 0) {
            mismatched_rows++;
        }
    }
    printf("  PIE frame, DMA-fed bands of %d rows: codes to PSRAM %.2f ms, to internal %.2f ms"
           " (%d rows differ from the reference)\n",
           BAND_ROWS, to_psram / 1000.0, to_internal / 1000.0, mismatched_rows);

    uint8_t* output_ring = heap_caps_aligned_alloc(64, BAND_SLOTS * OUTPUT_BAND_BYTES,
                                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    async_memcpy_handle_t writer = NULL;
    if (output_ring && install_fastest_copier(&config, &writer) == ESP_OK) {
        int64_t both_ways = 0;
        memset(frame_psram, 0, FRAME_BYTES);
        for (int pass = 0; pass < 2; pass++) {
            both_ways = time_dma_both_ways_frame(copier, writer, tables, transitions, band_ring,
                                                 output_ring, frame_psram);
        }
        mismatched_rows = 0;
        for (int row = 0; row < PANEL_HEIGHT; row++) {
            squid_render_transitions_scalar(tables, transitions + (size_t)row * PANEL_WIDTH,
                                          reference_row, PANEL_WIDTH);
            if (memcmp(reference_row, frame_psram + (size_t)row * (PANEL_WIDTH / 4),
                       sizeof(reference_row)) != 0) {
                mismatched_rows++;
            }
        }
        printf("  PIE frame, DMA in and out (CPU on internal RAM only): %.2f ms"
               " (%d rows differ from the reference)\n",
               both_ways / 1000.0, mismatched_rows);
        esp_async_memcpy_uninstall(writer);
    } else {
        printf("  DMA in and out: setup failed\n");
    }
    heap_caps_free(output_ring);
    esp_async_memcpy_uninstall(copier);
    heap_caps_free(band_ring);
}

static void measure_memory_split(const squid_phase_tables_t* tables) {
    uint8_t* transitions = allocate(TRANSITION_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* frame_psram = allocate(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* frame_internal = allocate(FRAME_BYTES, MALLOC_CAP_INTERNAL);
    if (!transitions || !frame_psram || !frame_internal) goto done;
    fill_random(transitions, TRANSITION_BYTES);
    uint32_t sum = 0;

    printf("\nwhere the PSRAM time goes (one frame = %u KB transitions in, %u KB codes out):\n",
           (unsigned)(TRANSITION_BYTES / 1024), (unsigned)(FRAME_BYTES / 1024));
    time_read(transitions, TRANSITION_BYTES, &sum);
    int64_t read_us = time_read(transitions, TRANSITION_BYTES, &sum);
    printf("  read  %u KB from PSRAM: %.2f ms (%.0f MB/s)\n", (unsigned)(TRANSITION_BYTES / 1024),
           read_us / 1000.0, TRANSITION_BYTES / (double)read_us);
    time_write(frame_psram, FRAME_BYTES);
    int64_t write_us = time_write(frame_psram, FRAME_BYTES);
    printf("  write %u KB to PSRAM:   %.2f ms (%.0f MB/s)\n", (unsigned)(FRAME_BYTES / 1024),
           write_us / 1000.0, FRAME_BYTES / (double)write_us);
    int64_t internal_write_us = time_write(frame_internal, FRAME_BYTES);
    printf("  write %u KB internal:   %.2f ms\n", (unsigned)(FRAME_BYTES / 1024),
           internal_write_us / 1000.0);

    int64_t one_core_psram = 0, one_core_internal = 0;
    for (int pass = 0; pass < 2; pass++) {
        int64_t start = esp_timer_get_time();
        render_rows_vector(tables, transitions, frame_psram, 0, PANEL_HEIGHT);
        one_core_psram = esp_timer_get_time() - start;
        start = esp_timer_get_time();
        render_rows_vector(tables, transitions, frame_internal, 0, PANEL_HEIGHT);
        one_core_internal = esp_timer_get_time() - start;
    }
    printf("  PIE frame, 1 core:  codes to PSRAM %.2f ms, codes to internal %.2f ms\n",
           one_core_psram / 1000.0, one_core_internal / 1000.0);

    static helper_job_t job;
    job.start = xSemaphoreCreateBinary();
    job.done = xSemaphoreCreateBinary();
    int other_core = xPortGetCoreID() == 0 ? 1 : 0;
    xTaskCreatePinnedToCore(helper_task, "render_helper", 4096, &job, 20, NULL, other_core);
    int64_t two_core_psram = 0, two_core_internal = 0;
    for (int pass = 0; pass < 2; pass++) {
        two_core_psram = time_two_core_frame(&job, tables, transitions, frame_psram,
                                             PANEL_HEIGHT / 2);
        two_core_internal = time_two_core_frame(&job, tables, transitions, frame_internal,
                                                PANEL_HEIGHT / 2);
    }
    printf("  PIE frame, 2 cores: codes to PSRAM %.2f ms, codes to internal %.2f ms\n",
           two_core_psram / 1000.0, two_core_internal / 1000.0);
    measure_dma_copy(transitions);
    measure_pipelined_frames(tables, transitions, frame_psram, frame_internal);
    printf("  (checksum %u)\n", (unsigned)sum);
done:
    heap_caps_free(transitions);
    heap_caps_free(frame_psram);
    heap_caps_free(frame_internal);
}

/* ---- whole updates ---- */

static squid_err_t discard_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                               int repeat_count) {
    (void)context;
    (void)drive_rows;
    (void)row_count;
    (void)repeat_count;
    return SQUID_OK;
}

static void paint_random_grays(uint8_t* image) {
    fill_random(image, IMAGE_BYTES);
}

/* As paint_random_grays, but only black and white: the only targets DU can show. */
static void paint_random_black_and_white(uint8_t* image) {
    paint_random_grays(image);
    for (int byte_index = 0; byte_index < IMAGE_BYTES; byte_index++) {
        /* Each pixel's low bit decides: 0x1 -> 0xF, 0x0 -> 0x0. */
        image[byte_index] = (uint8_t)((image[byte_index] & 0x11) * 0xF);
    }
}

/* Black "text" on white: 12-pixel lines on a 16-pixel pitch, 30% ink, margins. */
static void paint_text_page(uint8_t* image) {
    memset(image, 0xFF, IMAGE_BYTES);
    for (int row = 40; row < PANEL_HEIGHT - 40; row++) {
        if (row % 16 >= 12) continue;
        for (int pixel_index = 48; pixel_index < PANEL_WIDTH - 48; pixel_index++) {
            if (next_random() % 10 < 3) {
                squid_level_set(image + (size_t)row * (PANEL_WIDTH / 2), pixel_index, SQUID_LEVEL_BLACK);
            }
        }
    }
}

static void paint_white(uint8_t* image) {
    memset(image, 0xFF, IMAGE_BYTES);
}

typedef void (*painter_t)(uint8_t* image);

static void measure_update(const char* label, painter_t paint_before, painter_t paint_after,
                           int mode, unsigned flags, const squid_rect_t* area,
                           uint32_t frame_scan_us) {
    uint8_t* before_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* after_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* glass_state = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* frame = allocate(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* transitions = allocate(TRANSITION_BYTES, MALLOC_CAP_SPIRAM);
    if (!before_image || !after_image || !glass_state || !frame || !transitions) goto done;
    paint_before(before_image);
    paint_after(after_image);

    printf("%-34s", label);
    for (int use_transitions = 0; use_transitions <= 1; use_transitions++) {
        squid_engine_config_t config = {
            .width = PANEL_WIDTH,
            .height = PANEL_HEIGHT,
            .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
            .use_transition_buffer = use_transitions != 0,
            .glass_state_buffer = glass_state,
            .frame_buffer = frame,
            .transition_buffer = transitions,
        };
        squid_engine_t* engine = NULL;
        if (squid_engine_create(&config, &engine) != SQUID_OK) {
            printf(" engine creation failed\n");
            goto done;
        }
        memcpy(glass_state, before_image, IMAGE_BYTES);
        squid_frame_sink_t sink = {.context = NULL, .scan_frame = discard_frame};
        squid_update_request_t request = {
            .target_image = after_image,
            .waveform = squid_waveform_metalio(),
            .mode = mode,
            .temperature_celsius = 25,
            .area = area,
            .flags = flags,
        };
        squid_update_stats_t stats;
        int64_t start = esp_timer_get_time();
        squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
        int64_t cpu_us = esp_timer_get_time() - start;
        squid_engine_destroy(engine);
        if (result != SQUID_OK) {
            printf(" update failed (%d)\n", result);
            goto done;
        }
        if (!use_transitions) {
            printf(" scan %6.1f ms (%2d frames, %2d rendered) | CPU:",
                   stats.frames_scanned * frame_scan_us / 1000.0, stats.frames_scanned,
                   stats.frames_rendered);
        }
        printf(" %s %6.1f ms", use_transitions ? "transitions+PIE" : "direct", cpu_us / 1000.0);
    }
    printf("\n");
done:
    heap_caps_free(before_image);
    heap_caps_free(after_image);
    heap_caps_free(glass_state);
    heap_caps_free(frame);
    heap_caps_free(transitions);
}

/* ---- where the analysis time goes ---- */

/* Reads the target and glass images word by word and writes two transition
 * words per pair, the same memory traffic as the engine's analysis with almost
 * no compute. The result is the memory floor for that step. */
static int64_t time_streaming_analysis_traffic(const uint8_t* target_image,
                                               const uint8_t* glass_image,
                                               uint8_t* transitions) {
    const uint32_t* target_words = (const uint32_t*)target_image;
    const uint32_t* glass_words = (const uint32_t*)glass_image;
    uint32_t* transition_words = (uint32_t*)transitions;
    size_t word_count = IMAGE_BYTES / 4;
    int64_t start = esp_timer_get_time();
    for (size_t word_index = 0; word_index < word_count; word_index++) {
        uint32_t target_word = target_words[word_index];
        uint32_t glass_word = glass_words[word_index];
        transition_words[2 * word_index] = target_word ^ glass_word;
        transition_words[2 * word_index + 1] = target_word & glass_word;
    }
    return esp_timer_get_time() - start;
}

/* Engine analysis time alone (stats.analysis_us), for one text page to another. */
static void measure_engine_analysis(const char* label, uint8_t* before_image,
                                    uint8_t* after_image, uint8_t* glass_state, uint8_t* frame,
                                    uint8_t* transitions, unsigned flags) {
    squid_engine_config_t config = {
        .width = PANEL_WIDTH,
        .height = PANEL_HEIGHT,
        .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
        .use_transition_buffer = true,
        .glass_state_buffer = glass_state,
        .frame_buffer = frame,
        .transition_buffer = transitions,
        .clock_us = esp_timer_get_time,
    };
    squid_engine_t* engine = NULL;
    if (squid_engine_create(&config, &engine) != SQUID_OK) {
        printf("  %-28s engine creation failed\n", label);
        return;
    }
    for (int run = 0; run < 3; run++) {
        memcpy(glass_state, before_image, IMAGE_BYTES);
        squid_frame_sink_t sink = {.context = NULL, .scan_frame = discard_frame};
        squid_update_request_t request = {
            .target_image = after_image,
            .waveform = squid_waveform_metalio(),
            .mode = SQUID_MODE_GC16,
            .temperature_celsius = 25,
            .flags = flags,
        };
        squid_update_stats_t stats;
        squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
        printf("  %-28s analysis %6.1f ms, first frame render %5.1f ms (result %d)\n", label,
               stats.analysis_us / 1000.0, stats.first_frame_render_us / 1000.0, result);
    }
    squid_engine_destroy(engine);
}

static void measure_analysis_split(void) {
    uint8_t* before_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* after_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* glass_state = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* frame = allocate(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* transitions = allocate(TRANSITION_BYTES, MALLOC_CAP_SPIRAM);
    if (!before_image || !after_image || !glass_state || !frame || !transitions) goto done;
    paint_text_page(before_image);
    paint_text_page(after_image);
    memcpy(glass_state, before_image, IMAGE_BYTES);

    printf("\nanalysis split, all buffers in PSRAM (image %u KB, transitions %u KB):\n",
           (unsigned)(IMAGE_BYTES / 1024), (unsigned)(TRANSITION_BYTES / 1024));
    for (int run = 0; run < 3; run++) {
        uint32_t checksum = 0;
        int64_t read_target_us = time_read(after_image, IMAGE_BYTES, &checksum);
        int64_t read_glass_us = time_read(glass_state, IMAGE_BYTES, &checksum);
        int64_t write_transitions_us = time_write(transitions, TRANSITION_BYTES);
        int64_t streaming_us = time_streaming_analysis_traffic(after_image, glass_state,
                                                               transitions);
        printf("  read target %5.1f + glass %5.1f ms, write transitions %5.1f ms, "
               "all in one loop %5.1f ms (checksum %08lx)\n",
               read_target_us / 1000.0, read_glass_us / 1000.0, write_transitions_us / 1000.0,
               streaming_us / 1000.0, (unsigned long)checksum);
    }
    /* The vector transition builder on the silicon, against plain C. */
    {
        uint8_t* reference = transitions;
        uint8_t* vector_output = frame; /* reused: one row of 1216 bytes fits */
        int mismatched_rows = 0;
        for (int row = 0; row < PANEL_HEIGHT; row++) {
            const uint8_t* target_row = after_image + (size_t)row * (PANEL_WIDTH / 2);
            const uint8_t* glass_row = before_image + (size_t)row * (PANEL_WIDTH / 2);
            squid_build_transition_row(target_row, glass_row, reference, PANEL_WIDTH);
            squid_transitions_from_images_vector(target_row, glass_row, vector_output,
                                               PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
            if (memcmp(reference, vector_output, PANEL_WIDTH) != 0) {
                if (mismatched_rows == 0) {
                    for (int pixel = 0; pixel < PANEL_WIDTH; pixel++) {
                        if (reference[pixel] == vector_output[pixel]) continue;
                        int block_start = pixel / 32 * 32;
                        printf("  vector builder MISMATCH row %d pixel %d\n  target ", row, pixel);
                        for (int index = 0; index < 16; index++) printf("%02x", target_row[block_start / 2 + index]);
                        printf("\n  glass  ");
                        for (int index = 0; index < 16; index++) printf("%02x", glass_row[block_start / 2 + index]);
                        printf("\n  want   ");
                        for (int index = 0; index < 32; index++) printf("%02x", reference[block_start + index]);
                        printf("\n  got    ");
                        for (int index = 0; index < 32; index++) printf("%02x", vector_output[block_start + index]);
                        printf("\n");
                        break;
                    }
                }
                mismatched_rows++;
            }
        }
        printf("  vector transition builder vs plain C: %d of %d rows differ\n", mismatched_rows,
               PANEL_HEIGHT);
        for (int run = 0; run < 3; run++) {
            int64_t start = esp_timer_get_time();
            for (int row = 0; row < PANEL_HEIGHT; row++) {
                squid_transitions_from_images_vector(after_image + (size_t)row * (PANEL_WIDTH / 2),
                                                   glass_state + (size_t)row * (PANEL_WIDTH / 2),
                                                   transitions + (size_t)row * PANEL_WIDTH,
                                                   PANEL_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
            }
            int64_t vector_us = esp_timer_get_time() - start;
            start = esp_timer_get_time();
            for (int row = 0; row < PANEL_HEIGHT; row++) {
                squid_build_transition_row(after_image + (size_t)row * (PANEL_WIDTH / 2),
                                         glass_state + (size_t)row * (PANEL_WIDTH / 2),
                                         transitions + (size_t)row * PANEL_WIDTH, PANEL_WIDTH);
            }
            int64_t scalar_us = esp_timer_get_time() - start;
            printf("  whole image of transitions: vector %5.1f ms, plain C %5.1f ms\n",
                   vector_us / 1000.0, scalar_us / 1000.0);
        }
    }
    measure_engine_analysis("GC16 changed only", before_image, after_image, glass_state, frame,
                            transitions, 0);
    measure_engine_analysis("GC16 drive all", before_image, after_image, glass_state, frame,
                            transitions, SQUID_UPDATE_DRIVE_ALL_PIXELS);
done:
    heap_caps_free(before_image);
    heap_caps_free(after_image);
    heap_caps_free(glass_state);
    heap_caps_free(frame);
    heap_caps_free(transitions);
}

/* ---- banded rendering: DMA copies bands of transition rows to internal RAM ---- */

/* A sink that keeps a checksum of every frame, to compare two ways of rendering. */
typedef struct {
    uint32_t checksum;
    int frames;
} checksum_sink_t;

static squid_err_t checksum_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                                int repeat_count) {
    checksum_sink_t* sink = context;
    for (int row = 0; row < row_count; row++) {
        const uint32_t* words = (const uint32_t*)drive_rows[row];
        for (int index = 0; index < PANEL_WIDTH / 16; index++) {
            sink->checksum = sink->checksum * 31u + words[index] + (uint32_t)repeat_count;
        }
    }
    sink->frames++;
    return SQUID_OK;
}

/* One update rendered with the given band ring (band_rows 0: no copier). */
static void run_banded_update(const char* label, const uint8_t* before_image,
                              const uint8_t* after_image, uint8_t* glass_state, uint8_t* frame,
                              uint8_t* transitions, int mode, unsigned flags, int band_rows,
                              int band_slots) {
    squid_dma_copier_t* dma_copier = NULL;
    uint8_t* band_buffer = NULL;
    squid_engine_config_t config = {
        .width = PANEL_WIDTH,
        .height = PANEL_HEIGHT,
        .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
        .use_transition_buffer = true,
        .glass_state_buffer = glass_state,
        .frame_buffer = frame,
        .transition_buffer = transitions,
        .clock_us = esp_timer_get_time,
    };
    if (band_rows > 0) {
        band_buffer = heap_caps_aligned_alloc(64, (size_t)band_slots * band_rows * PANEL_WIDTH,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        if (!band_buffer || squid_dma_copier_create(band_slots, 64, &dma_copier) != SQUID_OK) {
            printf("  %-30s setup failed\n", label);
            heap_caps_free(band_buffer);
            return;
        }
        config.row_copier = squid_dma_copier_interface(dma_copier);
        config.band_buffer = band_buffer;
        config.band_rows = band_rows;
        config.band_slots = band_slots;
    }
    squid_engine_t* engine = NULL;
    if (squid_engine_create(&config, &engine) != SQUID_OK) {
        printf("  %-30s engine creation failed\n", label);
    } else {
        memcpy(glass_state, before_image, IMAGE_BYTES);
        checksum_sink_t checksum = {0};
        squid_frame_sink_t sink = {.context = &checksum, .scan_frame = checksum_frame};
        squid_update_request_t request = {
            .target_image = after_image,
            .waveform = squid_waveform_metalio(),
            .mode = mode,
            .temperature_celsius = 25,
            .flags = flags,
        };
        squid_update_stats_t stats;
        squid_err_t result = squid_engine_update(engine, &request, &sink, &stats);
        int rendered = stats.frames_rendered > 0 ? stats.frames_rendered : 1;
        printf("  %-30s render avg %5.2f ms, max %5.2f ms, first %5.2f ms, %2d rendered, "
               "%4d band copies, copy wait %5.2f ms, checksum %08lx (result %d)\n",
               label, stats.render_total_us / 1000.0 / rendered, stats.render_max_us / 1000.0,
               stats.first_frame_render_us / 1000.0, stats.frames_rendered, stats.band_copies,
               stats.copy_wait_total_us / 1000.0, (unsigned long)checksum.checksum, result);
        squid_engine_destroy(engine);
    }
    squid_dma_copier_destroy(dma_copier);
    heap_caps_free(band_buffer);
}

static void measure_banded_rendering(void) {
    uint8_t* before_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* after_image = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* glass_state = allocate(IMAGE_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* frame = allocate(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t* transitions = allocate(TRANSITION_BYTES, MALLOC_CAP_SPIRAM);
    if (!before_image || !after_image || !glass_state || !frame || !transitions) goto done;
    const struct {
        const char* name;
        painter_t before;
        painter_t after;
        int mode;
        unsigned flags;
    } cases[] = {
        {"GC16 full, random grays", paint_random_grays, paint_random_grays, SQUID_MODE_GC16,
         SQUID_UPDATE_DRIVE_ALL_PIXELS},
        {"GC16 changed, text -> text", paint_text_page, paint_text_page, SQUID_MODE_GC16, 0},
    };
    const struct {
        const char* name;
        int rows;
        int slots;
    } rings[] = {{"from PSRAM (no copier)", 0, 0}, {"bands 12 rows x 2", 12, 2},
                 {"bands 12 rows x 3", 12, 3},      {"bands 24 rows x 2", 24, 2},
                 {"bands 6 rows x 3", 6, 3}};
    printf("\nbanded rendering (same checksum = same frames):\n");
    for (size_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index++) {
        cases[case_index].before(before_image);
        cases[case_index].after(after_image);
        printf(" %s\n", cases[case_index].name);
        for (size_t ring = 0; ring < sizeof(rings) / sizeof(rings[0]); ring++) {
            run_banded_update(rings[ring].name, before_image, after_image, glass_state, frame,
                              transitions, cases[case_index].mode, cases[case_index].flags,
                              rings[ring].rows, rings[ring].slots);
        }
    }
done:
    heap_caps_free(before_image);
    heap_caps_free(after_image);
    heap_caps_free(glass_state);
    heap_caps_free(frame);
    heap_caps_free(transitions);
}

void run_frame_bench(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* gc16 =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GC16, 25);
    static squid_phase_lookup_t lookup;
    static squid_phase_tables_t tables;
    squid_phase_lookup_build(&lookup, gc16, 30);
    squid_phase_tables_build(&tables, &lookup, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS, false);

    printf("\nfree: internal %u KB (largest block %u KB), PSRAM %u KB\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    printf("one frame scans in 11.75 ms on this panel\n");
    measure_banded_rendering();
    measure_analysis_split();
    measure_full_frames(&tables, MALLOC_CAP_SPIRAM, "PSRAM");
    measure_memory_split(&tables);
    /* The full-frame buffers (~2.3 MB) do not fit internal RAM; the per-row
     * numbers above are the internal-RAM comparison. */

    const uint32_t frame_scan_us = 11747;
    squid_rect_t box = {.left = 500, .top = 400, .width = 200, .height = 120};
    printf("\nwhole updates, all buffers in PSRAM:\n");
    measure_update("GC16 full, random grays", paint_random_grays, paint_random_grays,
                   SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS, NULL, frame_scan_us);
    measure_update("GC16 full, text page -> text page", paint_text_page, paint_text_page,
                   SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS, NULL, frame_scan_us);
    measure_update("GL16 diff, text page -> text page", paint_text_page, paint_text_page,
                   SQUID_MODE_GL16, 0, NULL, frame_scan_us);
    measure_update("DU diff, white -> text page", paint_white, paint_text_page, SQUID_MODE_DU, 0,
                   NULL, frame_scan_us);
    measure_update("DU diff, 200x120 box", paint_white, paint_random_black_and_white, SQUID_MODE_DU, 0, &box,
                   frame_scan_us);
    printf("frame bench done\n");
}
