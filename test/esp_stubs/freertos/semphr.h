/* Host stub, see README.md. Taking a mutex that is already held fails the
 * test (it would deadlock); waiting for a semaphore lets time pass. */
#pragma once
#include "FreeRTOS.h"
typedef struct stub_semaphore* SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
int xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t ticks);
int xSemaphoreGive(SemaphoreHandle_t semaphore);
void vSemaphoreDelete(SemaphoreHandle_t semaphore);
