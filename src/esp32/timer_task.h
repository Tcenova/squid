/** @file
 * squid: esp_timer task helper. Internal to the library (not a public header).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

/** Waits until every timer callback that was already due has returned. Call it
 * after stopping a timer and before freeing what its callback uses. */
void squid_flush_timer_task(void);
