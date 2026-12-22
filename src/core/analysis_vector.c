/*
 * squid: transition bytes from the target and glass images, for the
 * analysis pass of the engine (engine.c, analyze_rows).
 *
 * Every pixel gets one byte, (target level << 4) | glass level, in pixel
 * order. Image bytes hold two pixels: the even pixel in the low nibble.
 *
 * Vector kernel (ESP32-S31 PIE, see pie_ops.h), one block = 32 pixels =
 * 16 bytes of each image in, 32 transition bytes out:
 *
 *   q0 = target bytes, q1 = glass bytes
 *   even pixels: ((target & 0x0F) << 4) | (glass & 0x0F)   -> q2
 *   odd pixels:  (target & 0xF0) | ((glass >> 4) & 0x0F)   -> q4
 *   The shifts are on 32-bit lanes. The left shift saturates on this core
 *   (measured: 0xF0F0FFFF << 4 gave 0xFFFFFFFF; the TRM lists a "sat"
 *   operand for ESP.VSL.U32), so the target is masked before it is shifted
 *   and the top bits are then zero. The right shift is masked after.
 *   byte-zip q2 with q4 -> pixels 0..15 in q2, 16..31 in q4, stored in order.
 *
 * 13 vector instructions per 32 pixels. The plain C version is
 * squid_build_transition_row (pixels.c).
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_pixels.h"

#if defined(__riscv_xespv) || defined(SQUID_USE_PIE_MODEL)
#if !defined(__riscv_xespv)
#define SQUID_PIE_EMULATE 1
#endif
#include "pie_ops.h"

/* The two nibble masks, loaded into every lane of q6 and q7. */
static const uint32_t nibble_masks[2] = {0x0F0F0F0Fu, 0xF0F0F0F0u};

void squid_transitions_from_images_vector(const uint8_t* target, const uint8_t* glass,
                                        uint8_t* transitions, int block_count) {
    const uint8_t* mask_pointer = (const uint8_t*)nibble_masks;
    const uint8_t* target_input = target;
    const uint8_t* glass_input = glass;
    uint8_t* output = transitions;
    const int nibble_shift = 4;

    PIE_VLDBC_32_IP(6, mask_pointer, 4); /* q6 = 0x0F in every byte */
    PIE_VLDBC_32_IP(7, mask_pointer, 4); /* q7 = 0xF0 in every byte */
    PIE_MOVX_W_SAR(nibble_shift);

    for (int block = 0; block < block_count; block++) {
        PIE_VLD_128_IP(0, target_input, 16);
        PIE_VLD_128_IP(1, glass_input, 16);
        /* Even pixels: target low nibble moved up, glass low nibble. */
        PIE_ANDQ(2, 0, 6);
        PIE_VSL_32(2, 2);
        PIE_ANDQ(3, 1, 6);
        PIE_ORQ(2, 2, 3);
        /* Odd pixels: target high nibble, glass high nibble moved down. */
        PIE_ANDQ(4, 0, 7);
        PIE_VSR_U32(5, 1);
        PIE_ANDQ(5, 5, 6);
        PIE_ORQ(4, 4, 5);
        /* Interleave even and odd into pixel order. */
        PIE_VZIP_8(2, 4);
        PIE_VST_128_IP(2, output, 16);
        PIE_VST_128_IP(4, output, 16);
    }
}

#else /* no vector unit in this build */

void squid_transitions_from_images_vector(const uint8_t* target, const uint8_t* glass,
                                        uint8_t* transitions, int block_count) {
    squid_build_transition_row(target, glass, transitions, block_count * SQUID_VECTOR_PIXEL_BLOCK);
}

#endif
