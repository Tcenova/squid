/*
 * SQUID: render kernel for the ESP32-S3. Contract: src/core/simd.h.
 * Keep it in step with the other chips' versions in src/arch.
 * SPDX-License-Identifier: MIT
 */
#include "../../core/simd.h"

#if SQUID_USE_SIMD && CONFIG_IDF_TARGET_ESP32S3
    .text
    .align 4
    .global squid_simd_render_transitions
    .type squid_simd_render_transitions, @function

// Output byte j holds pixels 4j..4j+3. The table for position p has pixel
// 4j+p's code already shifted into place, so a byte is four lookups ORed.
// low, high: 16-bit indices of 16 pixels. Leaves output byte j in the low
// byte of 32-bit lane j of result. second, third and fourth are overwritten;
// fourth may be a register of the previous call's indices.
.macro gather_16_pixels low, high, result, second, third, fourth
    ee.ldxq.32 \result, \low, a2, 0, 0
    ee.ldxq.32 \second, \low, a6, 0, 1
    ee.ldxq.32 \third, \low, a7, 0, 2
    ee.ldxq.32 \fourth, \low, a8, 0, 3
    ee.ldxq.32 \result, \low, a2, 1, 4
    ee.ldxq.32 \second, \low, a6, 1, 5
    ee.ldxq.32 \third, \low, a7, 1, 6
    ee.ldxq.32 \fourth, \low, a8, 1, 7
    ee.ldxq.32 \result, \high, a2, 2, 0
    ee.ldxq.32 \second, \high, a6, 2, 1
    ee.ldxq.32 \third, \high, a7, 2, 2
    ee.ldxq.32 \fourth, \high, a8, 2, 3
    ee.ldxq.32 \result, \high, a2, 3, 4
    ee.ldxq.32 \second, \high, a6, 3, 5
    ee.ldxq.32 \third, \high, a7, 3, 6
    ee.ldxq.32 \fourth, \high, a8, 3, 7
    ee.orq \result, \result, \second
    ee.orq \third, \third, \fourth
    ee.orq \result, \result, \third
.endm

// a2: gather tables, a3: transitions, a4: drive row, a5: blocks of 32 pixels.
// a2, a6, a7, a8: the tables for pixel positions 0..3.
squid_simd_render_transitions:
    entry a1, 16
    addmi a6, a2, 1024
    addmi a7, a6, 1024
    addmi a8, a7, 1024
    loopnez a5, .Lsquid_render_end
    // Widen 32 transition bytes to 16-bit table indices.
    ee.vld.128.ip q0, a3, 16
    ee.vld.128.ip q1, a3, 16
    ee.zero.q q2
    ee.vzip.8 q0, q2      // q0: pixels 0..7, q2: pixels 8..15
    ee.zero.q q3
    ee.vzip.8 q1, q3      // q1: pixels 16..23, q3: pixels 24..31
    gather_16_pixels q0, q2, q4, q5, q6, q7
    gather_16_pixels q1, q3, q5, q6, q7, q0
    // The low byte of every lane of q4, then q5, into the low half of q4.
    ee.vunzip.8 q4, q5
    ee.vunzip.8 q4, q6
    ee.vst.l.64.ip q4, a4, 8
.Lsquid_render_end:
    retw.n
    .size squid_simd_render_transitions, .-squid_simd_render_transitions
#endif
