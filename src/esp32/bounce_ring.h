/*
 * SQUID: which blocks of the bounce ring the DMA has finished with.
 *
 * The DMA goes round a ring of blocks in internal RAM; an interrupt at the end
 * of a block refills it while the DMA reads the others (scan_feed_bounce.c).
 * Interrupts can be held up, and two block ends inside one delay arrive as one
 * interrupt. Counting interrupts would then leave the refills a block behind
 * the DMA for the rest of the stream, with nothing to show for it. So the
 * interrupt asks the DMA which block it finished last, and this works out how
 * many ended since: the block tells it up to whole rounds, the time since the
 * last interrupt tells the rounds.
 *
 * A block has to be refilled before the DMA is round again, which is
 * block_count - 1 blocks after it ended. Later than that the panel got old
 * rows.
 *
 * No hardware in here, so the host tests it (test/test_scan_feed.c).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* For an interrupt that runs while the cache is off: always inlined into it. */
#define SQUID_ALWAYS_INLINE static inline __attribute__((always_inline))

/**
 * The fewest lines a block may have. LCD_CAM reads nothing in the two lines
 * without data between two frames, so the block being read then takes that much
 * longer. In shorter blocks two lines are too large a part of a round, and an
 * interrupt that is late, but in time, can be counted a round too late.
 */
#define SQUID_BOUNCE_RING_MIN_BLOCK_LINES 4

/** Where the DMA is in the ring, as of the last interrupt. */
typedef struct {
    int block_count;
    uint32_t block_us;     /**< how long the panel takes over a block */
    int next_block;        /**< the block that ends next */
    uint32_t last_look_us; /**< when the block ends were last counted; wraps */
} squid_bounce_ring_t;

/** The LCD starts now, with every block filled and the DMA at block 0. */
SQUID_ALWAYS_INLINE void squid_bounce_ring_start(squid_bounce_ring_t* ring, uint32_t now_us) {
    ring->next_block = 0;
    ring->last_look_us = now_us;
}

/**
 * How many blocks ended since the last look, the last of them `last_ended`.
 * 0: none, the interrupt was for one already counted.
 *
 * The last look came less than a block after a block's end, so the true count is
 * within one of the time passed, in blocks (a little more across the end of a
 * frame, see SQUID_BOUNCE_RING_MIN_BLOCK_LINES). The counts that fit last_ended
 * are whole rounds apart: only the nearest one is.
 */
SQUID_ALWAYS_INLINE int squid_bounce_ring_count_ended(const squid_bounce_ring_t* ring, int last_ended,
                                                      uint32_t now_us) {
    int ended = last_ended - ring->next_block + 1;
    if (ended < 0) ended += ring->block_count;
    if (ended >= ring->block_count) ended -= ring->block_count;
    uint32_t elapsed_us = now_us - ring->last_look_us;
    uint32_t round_us = ring->block_us * (uint32_t)ring->block_count;
    uint32_t nearest_until_us = (uint32_t)ended * ring->block_us + round_us / 2u;
    if (elapsed_us > nearest_until_us) {
        ended += (int)((elapsed_us - nearest_until_us + round_us - 1u) / round_us) * ring->block_count;
    }
    return ended;
}

/**
 * True when the DMA has started again on the block `index` places after
 * next_block, `ended` blocks after the last look: if it was not refilled by
 * then, the panel got its old rows.
 */
SQUID_ALWAYS_INLINE bool squid_bounce_ring_is_overtaken(const squid_bounce_ring_t* ring, int index, int ended) {
    return ended >= ring->block_count + index;
}

/** The `ended` blocks from next_block on are refilled. `now_us` is the time
 * they were counted at, not the time now. */
SQUID_ALWAYS_INLINE void squid_bounce_ring_advance(squid_bounce_ring_t* ring, int ended, uint32_t now_us) {
    ring->next_block = (ring->next_block + ended) % ring->block_count;
    ring->last_look_us = now_us;
}
