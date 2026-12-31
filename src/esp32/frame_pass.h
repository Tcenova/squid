/*
 * SQUID: which rows of a frame one pass over the panel drives.
 *
 * On the ESP32-S3 the rows are in PSRAM, which cannot be read while a flash
 * write or erase has the cache switched off. The scan cannot wait for that.
 * Rows that cannot be read hold in this pass (0 V), and the frame is scanned
 * again for the rows left out. So every row is driven once for every frame
 * queued, however often the flash gets in the way; the update takes longer.
 *
 * What the pauses do to the image was measured on an ED047TC2: nothing to
 * text. Dark and middle grey levels come out lighter, by 12 to 16 % of black to
 * white after 80 to 90 extra passes in one update.
 *
 * No hardware in here, so the host tests it (test/test_scan_feed.c).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bounce_ring.h"

#define SQUID_FRAME_PASS_WORDS 64
#define SQUID_FRAME_PASS_MAX_ROWS (SQUID_FRAME_PASS_WORDS * 32)

/** What is still owed of the frame playing. */
typedef struct {
    uint32_t driven[SQUID_FRAME_PASS_WORDS]; /**< a bit per row, over all passes of this frame */
    bool row_left_out;                       /**< in this pass */
} squid_frame_pass_t;

/** The first pass over a new frame. */
SQUID_ALWAYS_INLINE void squid_frame_pass_begin(squid_frame_pass_t* pass) {
    for (int word = 0; word < SQUID_FRAME_PASS_WORDS; word++) pass->driven[word] = 0;
    pass->row_left_out = false;
}

/** Whether to drive `row` in this pass; it holds otherwise. `readable`: the row
 * can be read now. Call it once per row and pass. */
SQUID_ALWAYS_INLINE bool squid_frame_pass_drives(squid_frame_pass_t* pass, int row, bool readable) {
    uint32_t* word = &pass->driven[row / 32];
    uint32_t bit = 1u << (row % 32);
    if (*word & bit) return false;
    if (!readable) {
        pass->row_left_out = true;
        return false;
    }
    *word |= bit;
    return true;
}

/** At the end of a pass: true when the same frame needs another one, which is
 * then set up. */
SQUID_ALWAYS_INLINE bool squid_frame_pass_end(squid_frame_pass_t* pass) {
    bool again = pass->row_left_out;
    pass->row_left_out = false;
    return again;
}
