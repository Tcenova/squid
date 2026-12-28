/*
 * SQUID: transition kernel for the ESP32-S3. Contract: src/core/simd.h.
 * Keep it in step with the other chips' versions in src/arch.
 * SPDX-License-Identifier: MIT
 */
#include "../../core/simd.h"

#if SQUID_USE_SIMD && CONFIG_IDF_TARGET_ESP32S3
    .text
    .align 4
    .global squid_simd_build_transitions
    .type squid_simd_build_transitions, @function

// a2: target, a3: glass, a4: transitions, a5: blocks of 32 pixels, a6: nibble masks.
// The even pixel of an image byte is its low nibble. Transition byte: target << 4 | glass.
// The shifts work on 32-bit lanes, so bits cross bytes unless masked.
// The right shift fills with copies of the sign bit, so its result is masked.
squid_simd_build_transitions:
    entry a1, 16
    ee.vldbc.32.ip q6, a6, 4   // 0x0F in every byte
    ee.vldbc.32.ip q7, a6, 0   // 0xF0 in every byte
    ssai 4
    loopnez a5, .Lsquid_build_end
    ee.vld.128.ip q0, a2, 16
    ee.vld.128.ip q1, a3, 16
    // Even pixels: target low nibble moved up, glass low nibble.
    ee.andq q2, q0, q6
    ee.vsl.32 q2, q2
    ee.andq q3, q1, q6
    ee.orq q2, q2, q3
    // Odd pixels: target high nibble, glass high nibble moved down.
    ee.andq q4, q0, q7
    ee.vsr.32 q5, q1
    ee.andq q5, q5, q6
    ee.orq q4, q4, q5
    // Interleave even and odd into pixel order.
    ee.vzip.8 q2, q4
    ee.vst.128.ip q2, a4, 16
    ee.vst.128.ip q4, a4, 16
.Lsquid_build_end:
    retw.n
    .size squid_simd_build_transitions, .-squid_simd_build_transitions
#endif
