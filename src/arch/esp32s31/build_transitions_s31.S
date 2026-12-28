/*
 * SQUID: transition kernel for the ESP32-S31. Contract: src/core/simd.h.
 * Keep it in step with the other chips' versions in src/arch.
 * SPDX-License-Identifier: MIT
 */
#include "../../core/simd.h"

#if SQUID_USE_SIMD && CONFIG_IDF_TARGET_ESP32S31
    .text
    .balign 4
    .global squid_simd_build_transitions
    .type squid_simd_build_transitions, @function

// a0: target, a1: glass, a2: transitions, a3: blocks of 32 pixels, a4: nibble masks.
// The even pixel of an image byte is its low nibble. Transition byte: target << 4 | glass.
// The shifts work on 32-bit lanes, so bits cross bytes unless masked.
// The left shift saturates, so its input is masked.
squid_simd_build_transitions:
    esp.vldbc.32.ip q6, a4, 4   // 0x0F in every byte
    esp.vldbc.32.ip q7, a4, 0   // 0xF0 in every byte
    li a5, 4
    esp.movx.w.sar a5
0:
    esp.vld.128.ip q0, a0, 16
    esp.vld.128.ip q1, a1, 16
    // Even pixels: target low nibble moved up, glass low nibble.
    esp.andq q2, q0, q6
    esp.vsl.u32 q2, q2
    esp.andq q3, q1, q6
    esp.orq q2, q2, q3
    // Odd pixels: target high nibble, glass high nibble moved down.
    esp.andq q4, q0, q7
    esp.vsr.u32 q5, q1
    esp.andq q5, q5, q6
    esp.orq q4, q4, q5
    // Interleave even and odd into pixel order.
    esp.vzip.8 q2, q4
    esp.vst.128.ip q2, a2, 16
    esp.vst.128.ip q4, a2, 16
    addi a3, a3, -1
    bnez a3, 0b
    ret
    .size squid_simd_build_transitions, .-squid_simd_build_transitions
#endif
