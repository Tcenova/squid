/*
 * squid: row copier on the AXI GDMA (see squid_dma_copier.h).
 *
 * Every completed copy gives a counting semaphore from the DMA interrupt;
 * wait_copies takes it once per copy it still needs, so the renderer sleeps
 * instead of spinning while a band is still on its way.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_dma_copier.h"

#include <stdbool.h>
#include <stdlib.h>

#include "esp_async_memcpy.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "soc/soc_caps.h"

/* A band of 24 rows of 1216 bytes takes ~0.2 ms at the measured 166 MB/s:
 * anything this long means the DMA is stuck. */
#define COPY_TIMEOUT_MS 100

struct squid_dma_copier {
    async_memcpy_handle_t handle;
    SemaphoreHandle_t completions; /* given once per completed copy */
    uint32_t max_outstanding;      /* the semaphore's count limit */
    uint32_t started;              /* since begin_frame */
    uint32_t completed;            /* since begin_frame, as taken from the semaphore */
    uint32_t in_flight;            /* started and not yet taken from the semaphore, over frames */
    bool stuck;                    /* copies of an earlier frame never completed */
    squid_row_copier_t interface;
};

/* Interrupt callback of one finished copy: counts it on the semaphore. */
static bool on_copy_done(async_memcpy_handle_t handle, async_memcpy_event_t* event, void* argument) {
    (void)handle;
    (void)event;
    squid_dma_copier_t* copier = argument;
    BaseType_t higher_priority_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(copier->completions, &higher_priority_task_woken);
    return higher_priority_task_woken == pdTRUE;
}

/*
 * squid_row_copier_t.begin_frame. A frame that failed (a wait timed out) can
 * leave copies in flight; their completions must not count for this frame,
 * or its waits would return before its own bands arrived. They are taken
 * here first. If they still do not come, the copier refuses new copies (the
 * frame fails with SQUID_ERR_IO) until a later begin_frame sees them done.
 */
static void copier_begin_frame(void* context) {
    squid_dma_copier_t* copier = context;
    while (copier->in_flight > 0) {
        if (xSemaphoreTake(copier->completions, pdMS_TO_TICKS(COPY_TIMEOUT_MS)) != pdTRUE) break;
        copier->in_flight--;
    }
    copier->stuck = copier->in_flight > 0;
    copier->started = 0;
    copier->completed = 0;
}

/* squid_row_copier_t.start_copy. */
static squid_err_t copier_start(void* context, void* destination, const void* source, size_t size) {
    squid_dma_copier_t* copier = context;
    /* More in flight than the semaphore counts would lose completions. */
    if (copier->stuck || copier->in_flight >= copier->max_outstanding) return SQUID_ERR_IO;
    /* esp_async_memcpy takes a non-const source; it only reads it. */
    esp_err_t result =
        esp_async_memcpy(copier->handle, destination, (void*)source, size, on_copy_done, copier);
    if (result != ESP_OK) return SQUID_ERR_IO;
    copier->started++;
    copier->in_flight++;
    return SQUID_OK;
}

/* squid_row_copier_t.wait_copies: takes one completion per copy still owed. */
static squid_err_t copier_wait(void* context, uint32_t copy_count) {
    squid_dma_copier_t* copier = context;
    if (copy_count > copier->started) return SQUID_ERR_ARG;
    while (copier->completed < copy_count) {
        if (xSemaphoreTake(copier->completions, pdMS_TO_TICKS(COPY_TIMEOUT_MS)) != pdTRUE) {
            return SQUID_ERR_IO;
        }
        copier->completed++;
        copier->in_flight--;
    }
    return SQUID_OK;
}

squid_err_t squid_dma_copier_create(int max_outstanding, int burst_bytes, squid_dma_copier_t** copier_out) {
    if (!copier_out || max_outstanding < 1) return SQUID_ERR_ARG;
    if (burst_bytes != 16 && burst_bytes != 32 && burst_bytes != 64) return SQUID_ERR_ARG;
    squid_dma_copier_t* copier = calloc(1, sizeof(*copier));
    if (!copier) return SQUID_ERR_NO_MEM;
    copier->max_outstanding = (uint32_t)max_outstanding;
    copier->completions = xSemaphoreCreateCounting((UBaseType_t)max_outstanding, 0);
    if (!copier->completions) {
        free(copier);
        return SQUID_ERR_NO_MEM;
    }
    async_memcpy_config_t config = ASYNC_MEMCPY_DEFAULT_CONFIG();
    config.backlog = (uint32_t)max_outstanding + 1;
    config.dma_burst_size = (uint32_t)burst_bytes;
    /* The S31's AXI GDMA reaches PSRAM at full speed; the S3 has only AHB GDMA. */
#if SOC_AXI_GDMA_SUPPORTED
    esp_err_t install_result = esp_async_memcpy_install_gdma_axi(&config, &copier->handle);
#else
    esp_err_t install_result = esp_async_memcpy_install_gdma_ahb(&config, &copier->handle);
#endif
    if (install_result != ESP_OK) {
        vSemaphoreDelete(copier->completions);
        free(copier);
        return SQUID_ERR_IO;
    }
    copier->interface = (squid_row_copier_t){
        .context = copier,
        .begin_frame = copier_begin_frame,
        .start_copy = copier_start,
        .wait_copies = copier_wait,
    };
    *copier_out = copier;
    return SQUID_OK;
}

const squid_row_copier_t* squid_dma_copier_interface(squid_dma_copier_t* copier) {
    return copier ? &copier->interface : NULL;
}

void squid_dma_copier_destroy(squid_dma_copier_t* copier) {
    if (!copier) return;
    esp_async_memcpy_uninstall(copier->handle);
    vSemaphoreDelete(copier->completions);
    free(copier);
}
