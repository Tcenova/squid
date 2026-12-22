/*
 * squid: vector render kernel for the ESP32-S31 (PIE / Xespv 2.2).
 *
 * GCC does not auto-vectorize for this extension and has no intrinsics for
 * it, so the kernel is written one instruction per macro (pie_ops.h). The
 * same source runs on the host on a C model of each instruction, so the host
 * tests check it against the plain C kernel.
 *
 * One block = 32 pixels = 32 transition bytes in, 8 drive-code bytes out:
 *
 *   q0, q1  <- transitions of pixels 0..15 and 16..31
 *   zip each with zero -> 16-bit lanes: q0 = px 0..7, q2 = px 8..15,
 *                                       q1 = px 16..23, q3 = px 24..31
 *   Output byte j holds pixels 4j..4j+3. For pixels 0..15, register
 *   q(4+p) gathers, into its 32-bit lane j, the table entry of pixel 4j+p
 *   from table p (the code already shifted to position p). ORing q4..q7
 *   leaves output byte j in the low byte of lane j. Pixels 16..31 do the
 *   same into q5, q6, q7, q0 (q0's indices are used up by then).
 *   Two byte-unzips move the low byte of every lane together, and the low
 *   64 bits are stored.
 *
 * 47 vector instructions per 32 pixels, about 1.5 per pixel, against about
 * 7.6 for the scalar kernels on this core.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_pixels.h"

#if defined(__riscv_xespv) || defined(SQUID_USE_PIE_MODEL)
#if !defined(__riscv_xespv)
#define SQUID_PIE_EMULATE 1
#endif
#include "pie_ops.h"

bool squid_vector_kernel_available(void) {
    return true;
}

void squid_render_transitions_vector(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count) {
    const uint32_t* table0 = tables->gather_entry[0];
    const uint32_t* table1 = tables->gather_entry[1];
    const uint32_t* table2 = tables->gather_entry[2];
    const uint32_t* table3 = tables->gather_entry[3];
    const uint8_t* input = transitions;
    uint8_t* output = drive_row;

    for (int block = 0; block < block_count; block++) {
        /* Load 32 transition bytes and widen them to 16-bit indices. */
        PIE_VLD_128_IP(0, input, 16);
        PIE_VLD_128_IP(1, input, 16);
        PIE_ZERO_Q(2);
        PIE_VZIP_8(0, 2); /* q0 = pixels 0..7, q2 = pixels 8..15 */
        PIE_ZERO_Q(3);
        PIE_VZIP_8(1, 3); /* q1 = pixels 16..23, q3 = pixels 24..31 */

        /* Pixels 0..15: lane j of q(4+p) <- entry of pixel 4j+p in table p. */
        PIE_LDXQ_32(4, 0, table0, 0, 0); /* pixel 0 */
        PIE_LDXQ_32(5, 0, table1, 0, 1); /* pixel 1 */
        PIE_LDXQ_32(6, 0, table2, 0, 2); /* pixel 2 */
        PIE_LDXQ_32(7, 0, table3, 0, 3); /* pixel 3 */
        PIE_LDXQ_32(4, 0, table0, 1, 4); /* pixel 4 */
        PIE_LDXQ_32(5, 0, table1, 1, 5);
        PIE_LDXQ_32(6, 0, table2, 1, 6);
        PIE_LDXQ_32(7, 0, table3, 1, 7);
        PIE_LDXQ_32(4, 2, table0, 2, 0); /* pixel 8 */
        PIE_LDXQ_32(5, 2, table1, 2, 1);
        PIE_LDXQ_32(6, 2, table2, 2, 2);
        PIE_LDXQ_32(7, 2, table3, 2, 3);
        PIE_LDXQ_32(4, 2, table0, 3, 4); /* pixel 12 */
        PIE_LDXQ_32(5, 2, table1, 3, 5);
        PIE_LDXQ_32(6, 2, table2, 3, 6);
        PIE_LDXQ_32(7, 2, table3, 3, 7);
        PIE_ORQ(4, 4, 5);
        PIE_ORQ(6, 6, 7);
        PIE_ORQ(4, 4, 6); /* q4 lane j low byte = output byte j, j = 0..3 */

        /* Pixels 16..31, into q5, q6, q7, q0. */
        PIE_LDXQ_32(5, 1, table0, 0, 0); /* pixel 16 */
        PIE_LDXQ_32(6, 1, table1, 0, 1);
        PIE_LDXQ_32(7, 1, table2, 0, 2);
        PIE_LDXQ_32(0, 1, table3, 0, 3);
        PIE_LDXQ_32(5, 1, table0, 1, 4); /* pixel 20 */
        PIE_LDXQ_32(6, 1, table1, 1, 5);
        PIE_LDXQ_32(7, 1, table2, 1, 6);
        PIE_LDXQ_32(0, 1, table3, 1, 7);
        PIE_LDXQ_32(5, 3, table0, 2, 0); /* pixel 24 */
        PIE_LDXQ_32(6, 3, table1, 2, 1);
        PIE_LDXQ_32(7, 3, table2, 2, 2);
        PIE_LDXQ_32(0, 3, table3, 2, 3);
        PIE_LDXQ_32(5, 3, table0, 3, 4); /* pixel 28 */
        PIE_LDXQ_32(6, 3, table1, 3, 5);
        PIE_LDXQ_32(7, 3, table2, 3, 6);
        PIE_LDXQ_32(0, 3, table3, 3, 7);
        PIE_ORQ(5, 5, 6);
        PIE_ORQ(7, 7, 0);
        PIE_ORQ(5, 5, 7); /* q5 lane j low byte = output byte 4 + j */

        /* Bytes 0, 4, 8, 12 of q4 and q5 -> bytes 0..7 of q4, then store them. */
        PIE_VUNZIP_8(4, 5);
        PIE_VUNZIP_8(4, 6);
        PIE_VST_L_64_IP(4, output, 8);
    }
}

#else /* no vector unit in this build */

bool squid_vector_kernel_available(void) {
    return false;
}

void squid_render_transitions_vector(const squid_phase_tables_t* tables, const uint8_t* transitions,
                                   uint8_t* drive_row, int block_count) {
    squid_render_transitions_scalar(tables, transitions, drive_row,
                                  block_count * SQUID_VECTOR_PIXEL_BLOCK);
}

#endif
