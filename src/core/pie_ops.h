/*
 * squid: the ESP32-S31 / ESP32-P4 vector instructions (Xespv 2.2, "PIE")
 * used by the render kernel, one macro per instruction.
 *
 * On a chip with the extension (__riscv_xespv) each macro emits the real
 * instruction. Everywhere else, or when SQUID_PIE_EMULATE is defined, it runs a
 * C model of the instruction, written from the "Operation" pseudo-code in the
 * ESP32-P4 Technical Reference Manual v1.0, chapter 4 (sections given below).
 * The host tests run the kernel on the model; the on-target check
 * (benchmarks/kernels) confirms that the model matches the silicon.
 *
 * Register operands are literal numbers 0..7 (q0..q7). The compiler does not
 * know about q registers, so kernels must not call functions between macros.
 *
 * Hardware rules the model reproduces:
 *   - vector loads and stores ignore the low address bits ("force-alignment
 *     mode", TRM 4.4.3.1): 128-bit accesses clear 4 bits, 64-bit clear 3,
 *     32-bit clear 2. Misaligned data therefore loads the wrong bytes, in the
 *     model exactly as on hardware.
 *   - address operands must be one of x8..x15 or x24..x31 (TRM 4.4.1.1.1);
 *     the "cr" constraint restricts them to x8..x15.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdint.h>
#include <string.h>

#if defined(__riscv_xespv) && !defined(SQUID_PIE_EMULATE)

#define SQUID_PIE_NATIVE 1

/* TRM 4.7.2.262: qz = 0 */
#define PIE_ZERO_Q(qz) __asm__ volatile("esp.zero.q q" #qz)

/* TRM 4.7.2.312: qu = load128(pointer); pointer += increment */
#define PIE_VLD_128_IP(qu, pointer, increment) \
    __asm__ volatile("esp.vld.128.ip q" #qu ", %0, " #increment : "+cr"(pointer) : : "memory")

/* TRM 4.7.2.259: interleave the bytes of qx and qy (low halves into qx, high into qy) */
#define PIE_VZIP_8(qx, qy) __asm__ volatile("esp.vzip.8 q" #qx ", q" #qy)

/* TRM 4.7.2.254: de-interleave bytes (even bytes into qx, odd bytes into qy) */
#define PIE_VUNZIP_8(qx, qy) __asm__ volatile("esp.vunzip.8 q" #qx ", q" #qy)

/* TRM 4.7.2.305: qu.word[sel4] = load32(base + qw.halfword[sel8] * 4) */
#define PIE_LDXQ_32(qu, qw, base, sel4, sel8)                                                    \
    __asm__ volatile("esp.ldxq.32 q" #qu ", q" #qw ", %0, " #sel4 ", " #sel8 : : "cr"(base) \
                     : "memory")

/* TRM 4.7.2.204: qz = qx | qy */
#define PIE_ORQ(qz, qx, qy) __asm__ volatile("esp.orq q" #qz ", q" #qx ", q" #qy)

/* TRM 4.7.2.322: store64(pointer, qu low 64 bits); pointer += increment */
#define PIE_VST_L_64_IP(qu, pointer, increment) \
    __asm__ volatile("esp.vst.l.64.ip q" #qu ", %0, " #increment : "+cr"(pointer) : : "memory")

/* The instructions below are used by the analysis kernel (analysis_vector.c). */

/* TRM 4.7.2.202: qz = qx & qy */
#define PIE_ANDQ(qz, qx, qy) __asm__ volatile("esp.andq q" #qz ", q" #qx ", q" #qy)

/* TRM 4.7.2.244: SAR[5:0] (shift amount register) = value */
#define PIE_MOVX_W_SAR(value) __asm__ volatile("esp.movx.w.sar %0" : : "r"(value))

/* TRM 4.7.2.355: each 32-bit lane: qa.word[i] = qx.word[i] << SAR[5:0].
 * On the S31 the result saturates when bits are shifted out (measured in
 * kernel_bench; the TRM syntax has a "sat" operand), and the model saturates
 * the same way: a lane whose set bits would be shifted out becomes all ones. */
#define PIE_VSL_32(qa, qx) __asm__ volatile("esp.vsl.u32 q" #qa ", q" #qx)

/* TRM 4.7.2.346: each 32-bit lane: qa.word[i] = qx.word[i] >> SAR[5:0]. The
 * text there says the shift is arithmetic, the Operation shows an unsigned
 * shift; the model shifts in zeros. analysis_vector.c masks those bits off,
 * so it is correct either way. */
#define PIE_VSR_U32(qa, qx) __asm__ volatile("esp.vsr.u32 q" #qa ", q" #qx)

/* TRM 4.7.2.287: every 32-bit lane of qu = load32(pointer); pointer += increment */
#define PIE_VLDBC_32_IP(qu, pointer, increment) \
    __asm__ volatile("esp.vldbc.32.ip q" #qu ", %0, " #increment : "+cr"(pointer) : : "memory")

/* TRM 4.7.2.318: store128(pointer, qu); pointer += increment */
#define PIE_VST_128_IP(qu, pointer, increment) \
    __asm__ volatile("esp.vst.128.ip q" #qu ", %0, " #increment : "+cr"(pointer) : : "memory")

#else /* C model */

#define SQUID_PIE_NATIVE 0

typedef struct {
    uint8_t bytes[16];
} squid_pie_register_t;

/* The eight q registers of the model. One set per translation unit is
 * enough: the model is only used by single-threaded host tests. */
static squid_pie_register_t squid_pie_registers[8];

static inline const uint8_t* squid_pie_force_alignment(const void* address, uintptr_t alignment) {
    return (const uint8_t*)((uintptr_t)address & ~(alignment - 1));
}

static inline void squid_pie_zero_q(int destination) {
    memset(squid_pie_registers[destination].bytes, 0, 16);
}

static inline void squid_pie_vld_128(int destination, const void* address) {
    memcpy(squid_pie_registers[destination].bytes, squid_pie_force_alignment(address, 16), 16);
}

static inline void squid_pie_vzip_8(int first, int second) {
    squid_pie_register_t first_in = squid_pie_registers[first];
    squid_pie_register_t second_in = squid_pie_registers[second];
    for (int byte_index = 0; byte_index < 8; byte_index++) {
        squid_pie_registers[first].bytes[2 * byte_index] = first_in.bytes[byte_index];
        squid_pie_registers[first].bytes[2 * byte_index + 1] = second_in.bytes[byte_index];
        squid_pie_registers[second].bytes[2 * byte_index] = first_in.bytes[8 + byte_index];
        squid_pie_registers[second].bytes[2 * byte_index + 1] = second_in.bytes[8 + byte_index];
    }
}

static inline void squid_pie_vunzip_8(int first, int second) {
    squid_pie_register_t first_in = squid_pie_registers[first];
    squid_pie_register_t second_in = squid_pie_registers[second];
    for (int byte_index = 0; byte_index < 8; byte_index++) {
        squid_pie_registers[first].bytes[byte_index] = first_in.bytes[2 * byte_index];
        squid_pie_registers[first].bytes[8 + byte_index] = second_in.bytes[2 * byte_index];
        squid_pie_registers[second].bytes[byte_index] = first_in.bytes[2 * byte_index + 1];
        squid_pie_registers[second].bytes[8 + byte_index] = second_in.bytes[2 * byte_index + 1];
    }
}

static inline void squid_pie_ldxq_32(int destination, int index_register, const void* base,
                                   int word_lane, int halfword_lane) {
    const uint8_t* index_bytes = &squid_pie_registers[index_register].bytes[2 * halfword_lane];
    uint32_t table_index = (uint32_t)index_bytes[0] | ((uint32_t)index_bytes[1] << 8);
    const uint8_t* address = squid_pie_force_alignment((const uint8_t*)base + table_index * 4, 4);
    memcpy(&squid_pie_registers[destination].bytes[4 * word_lane], address, 4);
}

static inline void squid_pie_orq(int destination, int first, int second) {
    for (int byte_index = 0; byte_index < 16; byte_index++) {
        squid_pie_registers[destination].bytes[byte_index] =
            squid_pie_registers[first].bytes[byte_index] | squid_pie_registers[second].bytes[byte_index];
    }
}

static inline void squid_pie_vst_l_64(int source, void* address) {
    memcpy((void*)squid_pie_force_alignment(address, 8), squid_pie_registers[source].bytes, 8);
}

#define PIE_ZERO_Q(qz) squid_pie_zero_q(qz)
#define PIE_VLD_128_IP(qu, pointer, increment) \
    do {                                       \
        squid_pie_vld_128(qu, pointer);          \
        (pointer) += (increment);              \
    } while (0)
#define PIE_VZIP_8(qx, qy) squid_pie_vzip_8(qx, qy)
#define PIE_VUNZIP_8(qx, qy) squid_pie_vunzip_8(qx, qy)
#define PIE_LDXQ_32(qu, qw, base, sel4, sel8) squid_pie_ldxq_32(qu, qw, base, sel4, sel8)
#define PIE_ORQ(qz, qx, qy) squid_pie_orq(qz, qx, qy)
#define PIE_VST_L_64_IP(qu, pointer, increment) \
    do {                                        \
        squid_pie_vst_l_64(qu, pointer);          \
        (pointer) += (increment);               \
    } while (0)

/* The shift amount register (SAR, 6 bits) of the model. */
static int squid_pie_shift_amount;

static inline uint32_t squid_pie_lane(int register_index, int lane) {
    uint32_t value;
    memcpy(&value, &squid_pie_registers[register_index].bytes[4 * lane], 4);
    return value;
}

static inline void squid_pie_set_lane(int register_index, int lane, uint32_t value) {
    memcpy(&squid_pie_registers[register_index].bytes[4 * lane], &value, 4);
}

/* Shifts by SAR[5:0], as the silicon does (see PIE_VSL_32 for saturation). */
static inline uint32_t squid_pie_shift_left(uint32_t value) {
    int amount = squid_pie_shift_amount & 63;
    if (value == 0) return 0;
    if (amount >= 32 || (value << amount) >> amount != value) return UINT32_MAX; /* saturates */
    return value << amount;
}

static inline uint32_t squid_pie_shift_right(uint32_t value) {
    int amount = squid_pie_shift_amount & 63;
    return amount >= 32 ? 0 : value >> amount;
}

static inline void squid_pie_andq(int destination, int first, int second) {
    for (int byte_index = 0; byte_index < 16; byte_index++) {
        squid_pie_registers[destination].bytes[byte_index] =
            squid_pie_registers[first].bytes[byte_index] & squid_pie_registers[second].bytes[byte_index];
    }
}

static inline void squid_pie_vsl_32(int destination, int source) {
    for (int lane = 0; lane < 4; lane++) {
        squid_pie_set_lane(destination, lane, squid_pie_shift_left(squid_pie_lane(source, lane)));
    }
}

static inline void squid_pie_vsr_u32(int destination, int source) {
    for (int lane = 0; lane < 4; lane++) {
        squid_pie_set_lane(destination, lane, squid_pie_shift_right(squid_pie_lane(source, lane)));
    }
}

static inline void squid_pie_vldbc_32(int destination, const void* address) {
    uint32_t value;
    memcpy(&value, squid_pie_force_alignment(address, 4), 4);
    for (int lane = 0; lane < 4; lane++) squid_pie_set_lane(destination, lane, value);
}

static inline void squid_pie_vst_128(int source, void* address) {
    memcpy((void*)squid_pie_force_alignment(address, 16), squid_pie_registers[source].bytes, 16);
}

#define PIE_ANDQ(qz, qx, qy) squid_pie_andq(qz, qx, qy)
#define PIE_MOVX_W_SAR(value) (squid_pie_shift_amount = (int)(value))
#define PIE_VSL_32(qa, qx) squid_pie_vsl_32(qa, qx)
#define PIE_VSR_U32(qa, qx) squid_pie_vsr_u32(qa, qx)
#define PIE_VLDBC_32_IP(qu, pointer, increment) \
    do {                                        \
        squid_pie_vldbc_32(qu, pointer);          \
        (pointer) += (increment);               \
    } while (0)
#define PIE_VST_128_IP(qu, pointer, increment) \
    do {                                       \
        squid_pie_vst_128(qu, pointer);          \
        (pointer) += (increment);              \
    } while (0)

#endif
