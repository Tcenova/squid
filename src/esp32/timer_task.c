/*
 * squid: esp_timer task helper. See timer_task.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "timer_task.h"

#include <stddef.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* Used without memory for the flush timer: long enough for a callback to end. */
#define FALLBACK_WAIT_MS 200

static void signal_flushed(void* context) { xSemaphoreGive((SemaphoreHandle_t)context); }

void squid_flush_timer_task(void) {
    /* The timer task runs callbacks one at a time, in order, so a new timer that
     * is due now fires after them. */
    SemaphoreHandle_t flushed = xSemaphoreCreateBinary();
    esp_timer_handle_t flush_timer = NULL;
    const esp_timer_create_args_t flush_args = {
        .callback = signal_flushed,
        .arg = flushed,
        .name = "squid_flush",
    };
    if (flushed && esp_timer_create(&flush_args, &flush_timer) == ESP_OK &&
        esp_timer_start_once(flush_timer, 0) == ESP_OK) {
        xSemaphoreTake(flushed, portMAX_DELAY);
    } else {
        vTaskDelay(pdMS_TO_TICKS(FALLBACK_WAIT_MS) + 1);
    }
    if (flush_timer) esp_timer_delete(flush_timer);
    if (flushed) vSemaphoreDelete(flushed);
}
