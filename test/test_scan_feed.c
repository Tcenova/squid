/*
 * The ESP32-S3 feed's bookkeeping, without its hardware:
 *   - src/esp32/bounce_ring.h against a model of the DMA: interrupts held up for
 *     any length of time, block ends that arrive as one interrupt, the lines
 *     without data between two frames, blocks of every length. Either the panel gets every block in
 *     order, or the stream is reported as broken: never the one without the
 *     other;
 *   - src/esp32/frame_pass.h against flash writes of every pattern: every row of
 *     every frame is driven once, in frame order.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdbool.h>
#include <string.h>

#include "../src/esp32/bounce_ring.h"
#include "../src/esp32/frame_pass.h"
#include "test_framework.h"

/* ---- the bounce ring ---- */

#define BLOCKS 3
#define LINES_WITH_DATA 542 /* in a frame of the T5S3's panel */
#define LINES_WITHOUT_DATA 2
#define MAX_BLOCK_LINES 16
#define BLOCK_ENDS 2000

static uint32_t block_us;

typedef struct {
    bool got_old_rows; /* the panel got a block that was not refilled */
    bool reported;
    int caught_up;     /* interrupts that found two ends */
} stream_outcome_t;

/* block_end_us[n]: when the n-th block played, from 0, has been read. */
static uint32_t block_end_us[BLOCK_ENDS + 1];

/* `with_pauses`: the lines without data after every frame. The blocks go on from
 * one frame to the next, so the pause falls into another part of a block each time. */
static void set_block_ends(int lines, double line_time_us, bool with_pauses) {
    block_us = (uint32_t)(lines * line_time_us);
    for (int block = 0; block <= BLOCK_ENDS; block++) {
        int lines_read = (block + 1) * lines;
        if (with_pauses) lines_read += (lines_read - 1) / LINES_WITH_DATA * LINES_WITHOUT_DATA;
        block_end_us[block] = (uint32_t)(lines_read * line_time_us);
    }
}

/* 960 pixels at 20 MHz, as on the T5S3. */
static void set_t5s3_block_ends(bool with_pauses) { set_block_ends(MAX_BLOCK_LINES, 21.65, with_pauses); }

/* Blocks ended at `time_us`. */
static int count_ends_until(uint32_t time_us) {
    static int count = 0; /* the calls ask for rising times mostly */
    if (count > 0 && block_end_us[count - 1] > time_us) count = 0;
    while (count < BLOCK_ENDS && block_end_us[count] <= time_us) count++;
    return count;
}

/*
 * Plays a stream as scan_feed_bounce.c does. `get_delay_us(end)` is how long the
 * interrupt for a block's end is held up, `fill_us` what one refill takes, and
 * `clock_us` what the clock shows at the start.
 */
static stream_outcome_t play_stream(uint32_t (*get_delay_us)(int end), uint32_t fill_us, uint32_t clock_us) {
    stream_outcome_t outcome = {0};
    int contents[BLOCKS]; /* which part of the stream each block holds */
    for (int block = 0; block < BLOCKS; block++) contents[block] = block;
    int next_part = BLOCKS;
    int parts_checked = 0; /* parts the DMA has begun, checked against contents */
    squid_bounce_ring_t ring = {.block_count = BLOCKS, .block_us = block_us};
    squid_bounce_ring_start(&ring, clock_us);
    uint32_t interrupt_free_us = 0;
    int ends_seen = 0;
    while (ends_seen < BLOCK_ENDS - 8) {
        uint32_t now_us = block_end_us[ends_seen] + get_delay_us(ends_seen);
        if (now_us < interrupt_free_us) now_us = interrupt_free_us;
        ends_seen = count_ends_until(now_us); /* one interrupt for every end up to now */
        uint32_t looked_us = clock_us + now_us;
        int ended = squid_bounce_ring_count_ended(&ring, (ends_seen - 1) % BLOCKS, looked_us);
        for (; parts_checked <= ends_seen; parts_checked++) {
            if (contents[parts_checked % BLOCKS] != parts_checked) outcome.got_old_rows = true;
        }
        if (squid_bounce_ring_is_overtaken(&ring, 0, ended)) {
            outcome.reported = true;
            return outcome;
        }
        if (ended == 2) outcome.caught_up++;
        for (int index = 0; index < ended; index++) {
            now_us += fill_us;
            for (; parts_checked <= count_ends_until(now_us); parts_checked++) {
                if (contents[parts_checked % BLOCKS] != parts_checked) outcome.got_old_rows = true;
            }
            contents[(ring.next_block + index) % BLOCKS] = next_part++;
            int ended_now = squid_bounce_ring_count_ended(&ring, (count_ends_until(now_us) - 1) % BLOCKS,
                                                          clock_us + now_us);
            if (squid_bounce_ring_is_overtaken(&ring, index, ended_now)) {
                outcome.reported = true;
                return outcome;
            }
        }
        squid_bounce_ring_advance(&ring, ended, looked_us);
        interrupt_free_us = now_us;
        if (outcome.got_old_rows) return outcome;
    }
    return outcome;
}

static int delayed_end;
static uint32_t delay_us;
static uint32_t delay_none(int end) { (void)end; return 5; }
static uint32_t delay_one(int end) { return end == delayed_end ? delay_us : 5; }
static uint32_t delay_two(int end) { return end == delayed_end || end == delayed_end + 2 ? delay_us : 5; }
static uint32_t delay_at_random(int end) {
    (void)end;
    unsigned kind = test_random() % 100;
    return kind < 80 ? test_random() % 40 : kind < 97 ? test_random() % 400 : test_random() % delay_us;
}

static void test_ring_without_delays(void) {
    for (int with_pauses = 0; with_pauses < 2; with_pauses++) {
        set_t5s3_block_ends(with_pauses);
        stream_outcome_t outcome = play_stream(delay_none, 60, 0xFFFFF000u); /* the clock wraps on the way */
        CHECK(!outcome.got_old_rows);
        CHECK(!outcome.reported);
        CHECK_EQUAL_INT(0, outcome.caught_up);
    }
}

/* From the first interrupt of the stream on: that one has no earlier interrupt to count from. */
static void test_ring_with_interrupts_held_up(void) {
    int clean = 0, broken = 0, caught_up = 0;
    for (int with_pauses = 0; with_pauses < 2; with_pauses++) {
        set_t5s3_block_ends(with_pauses);
        for (delayed_end = 0; delayed_end < 2 * LINES_WITH_DATA / MAX_BLOCK_LINES + 3; delayed_end++) {
            for (delay_us = 0; delay_us < 2600; delay_us += 23) {
                stream_outcome_t one = play_stream(delay_one, 60, 0);
                CHECK_EQUAL_INT(one.got_old_rows, one.reported);
                if (delay_us < 500) CHECK(!one.reported);
                if (delay_us > 800) CHECK(one.reported);
                stream_outcome_t two = play_stream(delay_two, 60, 0);
                CHECK_EQUAL_INT(two.got_old_rows, two.reported);
                broken += one.reported + two.reported;
                clean += !one.reported + !two.reported;
                caught_up += one.caught_up + two.caught_up;
            }
        }
    }
    CHECK(clean > 100);
    CHECK(broken > 100);
    CHECK(caught_up > 100);
}

static void test_ring_with_random_delays(void) {
    int clean = 0, broken = 0;
    set_t5s3_block_ends(true);
    for (int run = 0; run < 2000; run++) {
        delay_us = 400 + test_random() % 1500;
        stream_outcome_t outcome = play_stream(delay_at_random, 20 + test_random() % 120, test_random());
        CHECK_EQUAL_INT(outcome.got_old_rows, outcome.reported);
        clean += !outcome.reported;
        broken += outcome.reported;
    }
    CHECK(clean > 100);
    CHECK(broken > 100);
}

/*
 * Rows of 1,008 bytes leave 4 lines to a block, and the two lines without data are
 * then half a block. Every delay up to four rounds, at every place around the end
 * of a frame.
 */
static void test_ring_with_short_blocks(void) {
    for (int lines = SQUID_BOUNCE_RING_MIN_BLOCK_LINES; lines < MAX_BLOCK_LINES; lines++) {
        set_block_ends(lines, 52.0, true);
        stream_outcome_t undisturbed = play_stream(delay_none, block_us / 6, 0);
        CHECK(!undisturbed.got_old_rows && !undisturbed.reported);
        int clean = 0, broken = 0;
        for (int frame = 1; frame <= 4; frame++) {
            int last_of_frame = frame * LINES_WITH_DATA / lines;
            for (delayed_end = last_of_frame - 6; delayed_end < last_of_frame + 4; delayed_end++) {
                for (delay_us = 0; delay_us < 12 * block_us; delay_us += block_us / 9) {
                    stream_outcome_t outcome = play_stream(delay_one, block_us / 6, 0);
                    CHECK_EQUAL_INT(outcome.got_old_rows, outcome.reported);
                    clean += !outcome.reported;
                    broken += outcome.reported;
                }
            }
        }
        CHECK(clean > 100);
        CHECK(broken > 100);
    }
}

/*
 * Why the LCD is started together with taking the time (squid_scan_feed_start_lcd):
 * a start time that is 600 us too early makes the first interrupt, which came in
 * time, count a round too many.
 */
static void test_ring_needs_the_exact_start(void) {
    set_t5s3_block_ends(true);
    squid_bounce_ring_t ring = {.block_count = BLOCKS, .block_us = block_us};
    squid_bounce_ring_start(&ring, 1000);
    int ended = squid_bounce_ring_count_ended(&ring, 0, 1000 + block_us);
    CHECK_EQUAL_INT(1, ended);
    CHECK(!squid_bounce_ring_is_overtaken(&ring, 0, ended));
    ended = squid_bounce_ring_count_ended(&ring, 0, 1000 + 600 + block_us);
    CHECK_EQUAL_INT(1 + BLOCKS, ended);
    CHECK(squid_bounce_ring_is_overtaken(&ring, 0, ended));
}

/* ---- the passes over a frame ---- */

#define FRAMES 26
#define ROWS 540
#define BLOCK_LINES 16

/*
 * Scans FRAMES frames block by block, as the refills do: a block goes on into
 * the next frame. `is_readable(block)` says whether rows can be read while that
 * block is filled. Returns the passes it took.
 */
static int scan_frames(bool (*is_readable)(int block)) {
    static int times_driven[FRAMES][ROWS];
    memset(times_driven, 0, sizeof(times_driven));
    squid_frame_pass_t pass;
    squid_frame_pass_begin(&pass);
    int frame = 0, passes = 0, row = 0;
    for (int block = 0; frame < FRAMES && passes < 10000; block++) {
        bool readable = is_readable(block);
        for (int line = 0; line < BLOCK_LINES && frame < FRAMES; line++) {
            if (squid_frame_pass_drives(&pass, row, readable)) {
                CHECK(readable);
                times_driven[frame][row]++;
            }
            if (++row < ROWS) continue;
            row = 0;
            passes++;
            if (squid_frame_pass_end(&pass)) continue;
            squid_frame_pass_begin(&pass);
            frame++;
        }
    }
    CHECK_EQUAL_INT(FRAMES, frame);
    for (int scanned = 0; scanned < frame; scanned++) {
        for (row = 0; row < ROWS; row++) CHECK_EQUAL_INT(1, times_driven[scanned][row]);
    }
    return passes;
}

static bool readable_always(int block) { (void)block; return true; }
static bool readable_but_once(int block) { return block != 100; }
/* A sector erase of about 45 ms, not quite four frames. */
static bool readable_but_for_an_erase(int block) { return block < 100 || block >= 100 + 130; }
static bool readable_after_the_start(int block) { return block >= 3; }
static bool readable_between_page_writes(int block) { return block % 3 == 0; }
/* A firmware update: sector after sector, a third of a frame between them. */
static bool readable_between_erases(int block) { return block % 160 < 12; }
static bool readable_at_random(int block) { (void)block; return test_random() % 10 != 0; }

static void test_every_row_is_driven_once(void) {
    CHECK_EQUAL_INT(FRAMES, scan_frames(readable_always));
    CHECK_EQUAL_INT(FRAMES + 1, scan_frames(readable_but_once));
    CHECK_EQUAL_INT(FRAMES + 4, scan_frames(readable_but_for_an_erase));
    CHECK_EQUAL_INT(FRAMES + 1, scan_frames(readable_after_the_start));
    CHECK(scan_frames(readable_between_page_writes) <= FRAMES * 4);
    CHECK(scan_frames(readable_between_erases) <= FRAMES * 30);
    for (int run = 0; run < 50; run++) scan_frames(readable_at_random);
}

int main(void) {
    RUN_TEST(test_ring_without_delays);
    RUN_TEST(test_ring_with_interrupts_held_up);
    RUN_TEST(test_ring_with_random_delays);
    RUN_TEST(test_ring_with_short_blocks);
    RUN_TEST(test_ring_needs_the_exact_start);
    RUN_TEST(test_every_row_is_driven_once);
    return test_summary();
}
