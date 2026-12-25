/*
 * SQUID tests: PNG and VCD writers (src/sim/png.c, src/sim/vcd.c).
 * Each file is written, then read back and checked by an independent parser.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "squid/squid_sim.h"
#include "test_framework.h"

#ifndef TEST_OUTPUT_DIR
#define TEST_OUTPUT_DIR "."
#endif

/* ---- PNG ---- */

static uint32_t read_big_endian32(const uint8_t* bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

static uint32_t reference_crc32(const uint8_t* data, size_t length) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t byte_index = 0; byte_index < length; byte_index++) {
        crc ^= data[byte_index];
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint8_t* read_whole_file(const char* path, size_t* length) {
    FILE* file = fopen(path, "rb");
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    uint8_t* contents = malloc((size_t)size);
    if (contents && fread(contents, 1, (size_t)size, file) != (size_t)size) {
        free(contents);
        contents = NULL;
    }
    fclose(file);
    *length = (size_t)size;
    return contents;
}

static void test_png_round_trip(void) {
    enum { WIDTH = 300, HEIGHT = 250 }; /* > 64 KB of data: several stored blocks */
    static uint8_t pixels[WIDTH * HEIGHT];
    for (int pixel = 0; pixel < WIDTH * HEIGHT; pixel++) pixels[pixel] = (uint8_t)(pixel * 7);
    const char* path = TEST_OUTPUT_DIR "/test_round_trip.png";
    CHECK_EQUAL_INT(SQUID_OK, squid_png_write_gray8(path, pixels, WIDTH, HEIGHT));

    size_t file_length = 0;
    uint8_t* file_bytes = read_whole_file(path, &file_length);
    CHECK(file_bytes != NULL);
    if (!file_bytes) return;
    static const uint8_t png_signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    CHECK(memcmp(file_bytes, png_signature, 8) == 0);

    /* Walk the chunks, verify every CRC, decode IHDR and the stored IDAT blocks. */
    size_t position = 8;
    int decoded_width = 0;
    int decoded_height = 0;
    static uint8_t decoded_scanlines[(WIDTH + 1) * HEIGHT];
    size_t decoded_length = 0;
    bool saw_end = false;
    while (position + 12 <= file_length && !saw_end) {
        uint32_t chunk_length = read_big_endian32(&file_bytes[position]);
        const uint8_t* chunk_type = &file_bytes[position + 4];
        const uint8_t* chunk_data = &file_bytes[position + 8];
        uint32_t stored_crc = read_big_endian32(&file_bytes[position + 8 + chunk_length]);
        CHECK(stored_crc == reference_crc32(chunk_type, chunk_length + 4));

        if (memcmp(chunk_type, "IHDR", 4) == 0) {
            decoded_width = (int)read_big_endian32(chunk_data);
            decoded_height = (int)read_big_endian32(chunk_data + 4);
            CHECK_EQUAL_INT(8, chunk_data[8]); /* bit depth */
            CHECK_EQUAL_INT(0, chunk_data[9]); /* grayscale */
        } else if (memcmp(chunk_type, "IDAT", 4) == 0) {
            size_t block_position = 2; /* skip the zlib header */
            bool final_block = false;
            while (!final_block) {
                final_block = chunk_data[block_position] & 1;
                uint32_t block_length = chunk_data[block_position + 1] |
                                        (uint32_t)chunk_data[block_position + 2] << 8;
                uint32_t complement = chunk_data[block_position + 3] |
                                      (uint32_t)chunk_data[block_position + 4] << 8;
                CHECK_EQUAL_INT(0xFFFF, block_length ^ complement);
                memcpy(&decoded_scanlines[decoded_length], &chunk_data[block_position + 5],
                       block_length);
                decoded_length += block_length;
                block_position += 5 + block_length;
            }
        } else if (memcmp(chunk_type, "IEND", 4) == 0) {
            saw_end = true;
        }
        position += 12 + chunk_length;
    }
    CHECK(saw_end);
    CHECK_EQUAL_INT(WIDTH, decoded_width);
    CHECK_EQUAL_INT(HEIGHT, decoded_height);
    CHECK_EQUAL_INT((WIDTH + 1) * HEIGHT, decoded_length);
    int wrong_bytes = 0;
    for (int row = 0; row < HEIGHT; row++) {
        if (decoded_scanlines[row * (WIDTH + 1)] != 0) wrong_bytes++; /* filter type */
        if (memcmp(&decoded_scanlines[row * (WIDTH + 1) + 1], &pixels[row * WIDTH], WIDTH) != 0) {
            wrong_bytes++;
        }
    }
    CHECK_EQUAL_INT(0, wrong_bytes);
    free(file_bytes);
}

/* ---- VCD ---- */

/*
 * Replay a VCD written by squid_vcd_write_scan and count, per line, the XCL
 * rising edges, the XCL clocks during which XLE was high, and whether SPV
 * was low. Only handles the subset of VCD the writer produces.
 */
typedef struct {
    int xcl_rising_edges;
    int clocks_with_xle_high[4];
    int clocks_with_xstl_low[4];
    bool spv_low_in_line[4];
} vcd_summary_t;

static void summarize_vcd(const char* path, uint32_t line_clocks, vcd_summary_t* summary) {
    memset(summary, 0, sizeof(*summary));
    FILE* file = fopen(path, "r");
    CHECK(file != NULL);
    if (!file) return;
    char text_line[64];
    bool xle_high = false;
    bool xstl_high = true;
    bool spv_high = true;
    while (fgets(text_line, sizeof(text_line), file)) {
        char value = text_line[0];
        char code = text_line[1];
        if (value == '1' && code == 'c') {
            /* A rising XCL edge: the writer emits other signals' changes right after it,
             * so count the previous clock's state when the next edge arrives. */
            if (summary->xcl_rising_edges > 0) {
                int clock_index = summary->xcl_rising_edges - 1;
                int line = clock_index / (int)line_clocks;
                if (line < 4) {
                    if (xle_high) summary->clocks_with_xle_high[line]++;
                    if (!xstl_high) summary->clocks_with_xstl_low[line]++;
                    if (!spv_high) summary->spv_low_in_line[line] = true;
                }
            }
            summary->xcl_rising_edges++;
        } else if ((value == '0' || value == '1') && code != '\n') {
            bool high = value == '1';
            if (code == 'l') xle_high = high;
            if (code == 's') xstl_high = high;
            if (code == 'v') spv_high = high;
        }
    }
    fclose(file);
}

static void test_vcd_shows_configured_line_timing(void) {
    squid_scan_timing_t timing = {
        .pixel_clock_hz = 20000000,
        .data_clocks = 8,
        .latch_enable_clocks = 3,
        .back_porch_clocks = 2,
        .front_porch_clocks = 7,
        .line_clocks = 20,
        .line_ns = 1000,
        .gate_clock_high_ns = 700,
        .gate_clock_low_ns = 300,
        .frame_lines = 4,
    };
    uint8_t row_data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t* drive_rows[1] = {row_data};
    const char* path = TEST_OUTPUT_DIR "/test_scan.vcd";
    CHECK_EQUAL_INT(SQUID_OK, squid_vcd_write_scan(path, &timing, 1, drive_rows, 1, 3));

    vcd_summary_t summary;
    summarize_vcd(path, timing.line_clocks, &summary);
    CHECK_EQUAL_INT(3 * 20, summary.xcl_rising_edges);
    CHECK_EQUAL_INT(3, summary.clocks_with_xle_high[0]);
    CHECK_EQUAL_INT(3, summary.clocks_with_xle_high[1]);
    CHECK_EQUAL_INT(0, summary.clocks_with_xstl_low[0]); /* lead-in line: no data */
    CHECK_EQUAL_INT(8, summary.clocks_with_xstl_low[1]); /* the one data row */
    CHECK(summary.spv_low_in_line[0]);
    CHECK(!summary.spv_low_in_line[1]);
}

int main(void) {
    printf("test_sim_output\n");
    RUN_TEST(test_png_round_trip);
    RUN_TEST(test_vcd_shows_configured_line_timing);
    return test_summary();
}
