/*
 * SQUID: render kernel for the ESP32-S31. Contract: src/core/simd.h.
 * Keep it in step with the other chips' versions in src/arch.
 * SPDX-License-Identifier: MIT
 */
#include "../../core/simd.h"

#if SQUID_USE_SIMD && CONFIG_IDF_TARGET_ESP32S31
    .text
    .balign 4
    .global squid_simd_render_transitions
    .type squid_simd_render_transitions, @function

// Output byte j holds pixels 4j..4j+3. The table for position p has pixel
// 4j+p's code already shifted into place, so a byte is four lookups ORed.
// low, high: 16-bit indices of 16 pixels. Leaves output byte j in the low
// byte of 32-bit lane j of result. second, third and fourth are overwritten;
// fourth may be a register of the previous call's indices.
.macro gather_16_pixels low, high, result, second, third, fourth
    esp.ldxq.32 \result, \low, a0, 0, 0
    esp.ldxq.32 \second, \low, a4, 0, 1
    esp.ldxq.32 \third, \low, a5, 0, 2
    esp.ldxq.32 \fourth, \low, t3, 0, 3
    esp.ldxq.32 \result, \low, a0, 1, 4
    esp.ldxq.32 \second, \low, a4, 1, 5
    esp.ldxq.32 \third, \low, a5, 1, 6
    esp.ldxq.32 \fourth, \low, t3, 1, 7
    esp.ldxq.32 \result, \high, a0, 2, 0
    esp.ldxq.32 \second, \high, a4, 2, 1
    esp.ldxq.32 \third, \high, a5, 2, 2
    esp.ldxq.32 \fourth, \high, t3, 2, 3
    esp.ldxq.32 \result, \high, a0, 3, 4
    esp.ldxq.32 \second, \high, a4, 3, 5
    esp.ldxq.32 \third, \high, a5, 3, 6
    esp.ldxq.32 \fourth, \high, t3, 3, 7
    esp.orq \result, \result, \second
    esp.orq \third, \third, \fourth
    esp.orq \result, \result, \third
.endm

// a0: gather tables, a1: transitions, a2: drive row, a3: blocks of 32 pixels.
// a0, a4, a5, t3: the tables for pixel positions 0..3.
squid_simd_render_transitions:
    addi a4, a0, 1024
    addi a5, a4, 1024
    addi t3, a5, 1024
0:
    // Widen 32 transition bytes to 16-bit table indices.
    esp.vld.128.ip q0, a1, 16
    esp.vld.128.ip q1, a1, 16
    esp.zero.q q2
    esp.vzip.8 q0, q2      // q0: pixels 0..7, q2: pixels 8..15
    esp.zero.q q3
    esp.vzip.8 q1, q3      // q1: pixels 16..23, q3: pixels 24..31
    gather_16_pixels q0, q2, q4, q5, q6, q7
    gather_16_pixels q1, q3, q5, q6, q7, q0
    // The low byte of every lane of q4, then q5, into the low half of q4.
    esp.vunzip.8 q4, q5
    esp.vunzip.8 q4, q6
    esp.vst.l.64.ip q4, a2, 8
    addi a3, a3, -1
    bnez a3, 0b
    ret
    .size squid_simd_render_transitions, .-squid_simd_render_transitions
#endif
