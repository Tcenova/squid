/*
 * SQUID tests: simulated time, timers and semaphores behind the ESP-IDF stubs.
 * Defines them: include it once per test program, after test_framework.h.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

struct stub_timer {
    esp_timer_create_args_t args;
    int64_t due_us; /* -1: not armed */
    struct stub_timer* next;
};
struct stub_semaphore {
    bool is_mutex;
    int count;
};

static int64_t stub_time_us;
static struct stub_timer* stub_timers;
static int stub_mutexes_held;
static bool stub_timer_start_fails;

/* Runs due timers. Not while a mutex is held: a real callback would wait for it. */
static void run_due_timers(void) {
    bool ran = true;
    while (ran && !stub_mutexes_held) {
        ran = false;
        for (struct stub_timer* timer = stub_timers; timer; timer = timer->next) {
            if (timer->due_us < 0 || timer->due_us > stub_time_us) continue;
            timer->due_us = -1;
            timer->args.callback(timer->args.arg);
            ran = true;
            break; /* the list may have changed */
        }
    }
}

static void advance_time_us(int64_t microseconds) {
    int64_t end_us = stub_time_us + microseconds;
    while (stub_time_us < end_us) {
        stub_time_us += end_us - stub_time_us < 1000 ? end_us - stub_time_us : 1000;
        run_due_timers();
    }
}

int64_t esp_timer_get_time(void) { return stub_time_us; }
esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* timer_out) {
    struct stub_timer* timer = calloc(1, sizeof(*timer));
    timer->args = *args;
    timer->due_us = -1;
    timer->next = stub_timers;
    stub_timers = timer;
    *timer_out = timer;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us) {
    if (stub_timer_start_fails) return ESP_FAIL;
    timer->due_us = stub_time_us + (int64_t)timeout_us;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t timer) {
    timer->due_us = -1;
    return ESP_OK;
}
esp_err_t esp_timer_delete(esp_timer_handle_t timer) {
    struct stub_timer** link = &stub_timers;
    while (*link != timer) link = &(*link)->next;
    *link = timer->next;
    free(timer);
    return ESP_OK;
}
void esp_rom_delay_us(uint32_t microseconds) { advance_time_us(microseconds); }
void vTaskDelay(TickType_t ticks) { advance_time_us((int64_t)ticks * 1000); }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(stub_time_us / 1000); }

static SemaphoreHandle_t create_semaphore(bool is_mutex) {
    SemaphoreHandle_t semaphore = calloc(1, sizeof(*semaphore));
    semaphore->is_mutex = is_mutex;
    semaphore->count = is_mutex ? 1 : 0;
    return semaphore;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return create_semaphore(true); }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return create_semaphore(false); }
int xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks) {
    (void)ticks;
    if (semaphore->is_mutex) {
        CHECK(semaphore->count == 1); /* taken twice: a deadlock */
        stub_mutexes_held++;
    }
    for (int wait_ms = 0; semaphore->count == 0 && wait_ms < 1000; wait_ms++) advance_time_us(1000);
    CHECK(semaphore->count == 1);
    semaphore->count = 0;
    return 1;
}
int xSemaphoreGive(SemaphoreHandle_t semaphore) {
    if (semaphore->is_mutex) stub_mutexes_held--;
    semaphore->count = 1;
    return 1;
}
void vSemaphoreDelete(SemaphoreHandle_t semaphore) { free(semaphore); }
