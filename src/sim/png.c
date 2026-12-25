/*
 * SQUID: minimal 8-bit grayscale PNG writer for the host tools.
 *
 * The image data is stored without compression ("stored" deflate blocks), so
 * no zlib is needed. Files are large but valid and open in any viewer.
 * Format references: PNG specification (W3C) and RFC 1950 / RFC 1951.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "squid/squid_sim.h"

/* Largest payload of one stored deflate block (RFC 1951 section 3.2.4). */
#define STORED_BLOCK_MAX_BYTES 65535u
/* Modulus of the Adler-32 checksum (RFC 1950). */
#define ADLER32_MODULUS 65521u

/* ---- CRC-32 as used by PNG chunks ---- */

static uint32_t crc_table[256];
static bool crc_table_ready;

/* Fills the CRC-32 table (PNG polynomial) on first use. */
static void build_crc_table(void) {
    if (crc_table_ready) return;
    for (uint32_t table_index = 0; table_index < 256; table_index++) {
        uint32_t remainder = table_index;
        for (int bit = 0; bit < 8; bit++) {
            remainder = (remainder & 1) ? 0xEDB88320u ^ (remainder >> 1) : remainder >> 1;
        }
        crc_table[table_index] = remainder;
    }
    crc_table_ready = true;
}

/* Extends a running CRC-32 over `length` bytes. */
static uint32_t crc_update(uint32_t crc, const uint8_t* data, size_t length) {
    for (size_t byte_index = 0; byte_index < length; byte_index++) {
        crc = crc_table[(crc ^ data[byte_index]) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

/* ---- byte output helpers ---- */

/* Writes `value` as 4 big-endian bytes, as PNG stores numbers. */
static void store_big_endian32(uint8_t* destination, uint32_t value) {
    destination[0] = (uint8_t)(value >> 24);
    destination[1] = (uint8_t)(value >> 16);
    destination[2] = (uint8_t)(value >> 8);
    destination[3] = (uint8_t)value;
}

/* Write one PNG chunk: length, type, data, CRC over type and data. */
static bool write_chunk(FILE* file, const char* chunk_type, const uint8_t* data, uint32_t length) {
    uint8_t header[8];
    store_big_endian32(header, length);
    memcpy(header + 4, chunk_type, 4);
    uint32_t crc = crc_update(0xFFFFFFFFu, header + 4, 4);
    crc = crc_update(crc, data, length) ^ 0xFFFFFFFFu;
    uint8_t trailer[4];
    store_big_endian32(trailer, crc);

    bool ok = fwrite(header, 1, sizeof(header), file) == sizeof(header);
    if (ok && length > 0) ok = fwrite(data, 1, length, file) == length;
    if (ok) ok = fwrite(trailer, 1, sizeof(trailer), file) == sizeof(trailer);
    return ok;
}

/*
 * Build the zlib stream for the IDAT chunk. PNG scanlines are each prefixed
 * by a filter-type byte; 0 means "no filter". Returns NULL on allocation
 * failure; *stream_length receives the size.
 */
static uint8_t* build_zlib_stream(const uint8_t* pixels, int width, int height,
                                  size_t* stream_length) {
    size_t scanline_bytes = (size_t)width + 1; /* filter byte + pixels */
    size_t raw_length = scanline_bytes * (size_t)height;
    size_t block_count = raw_length / STORED_BLOCK_MAX_BYTES + 1;
    /* 2 header bytes + 5 bytes per block header + data + 4 checksum bytes */
    size_t capacity = 2 + block_count * 5 + raw_length + 4;
    uint8_t* stream = malloc(capacity);
    if (!stream) return NULL;

    size_t write_position = 0;
    stream[write_position++] = 0x78; /* zlib header: deflate, 32 KB window */
    stream[write_position++] = 0x01; /* no preset dictionary, fastest level; header % 31 == 0 */

    uint32_t adler_low = 1;  /* Adler-32 running sums */
    uint32_t adler_high = 0;
    size_t raw_bytes_written = 0;
    while (raw_bytes_written < raw_length) {
        size_t remaining = raw_length - raw_bytes_written;
        uint32_t block_length =
            (uint32_t)(remaining > STORED_BLOCK_MAX_BYTES ? STORED_BLOCK_MAX_BYTES : remaining);
        bool is_final_block = (raw_bytes_written + block_length == raw_length);

        stream[write_position++] = is_final_block ? 1 : 0; /* BFINAL bit, BTYPE 00 = stored */
        stream[write_position++] = (uint8_t)block_length;
        stream[write_position++] = (uint8_t)(block_length >> 8);
        stream[write_position++] = (uint8_t)~block_length;
        stream[write_position++] = (uint8_t)(~block_length >> 8);

        for (uint32_t offset = 0; offset < block_length; offset++) {
            size_t raw_index = raw_bytes_written + offset;
            size_t row = raw_index / scanline_bytes;
            size_t column = raw_index % scanline_bytes;
            uint8_t value = (column == 0) ? 0 /* filter type */
                                          : pixels[row * (size_t)width + (column - 1)];
            stream[write_position++] = value;
            adler_low = (adler_low + value) % ADLER32_MODULUS;
            adler_high = (adler_high + adler_low) % ADLER32_MODULUS;
        }
        raw_bytes_written += block_length;
    }
    store_big_endian32(&stream[write_position], (adler_high << 16) | adler_low);
    write_position += 4;
    *stream_length = write_position;
    return stream;
}

squid_err_t squid_png_write_gray8(const char* path, const uint8_t* pixels, int width, int height) {
    if (!path || !pixels || width <= 0 || height <= 0) return SQUID_ERR_ARG;
    build_crc_table();

    size_t stream_length = 0;
    uint8_t* zlib_stream = build_zlib_stream(pixels, width, height, &stream_length);
    if (!zlib_stream) return SQUID_ERR_NO_MEM;

    uint8_t image_header[13];
    store_big_endian32(image_header, (uint32_t)width);
    store_big_endian32(image_header + 4, (uint32_t)height);
    image_header[8] = 8;  /* bit depth */
    image_header[9] = 0;  /* color type: grayscale */
    image_header[10] = 0; /* compression: deflate */
    image_header[11] = 0; /* filter method: adaptive (we use filter 0 everywhere) */
    image_header[12] = 0; /* no interlacing */

    static const uint8_t png_signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    FILE* file = fopen(path, "wb");
    bool ok = file != NULL;
    if (ok) ok = fwrite(png_signature, 1, sizeof(png_signature), file) == sizeof(png_signature);
    if (ok) ok = write_chunk(file, "IHDR", image_header, sizeof(image_header));
    if (ok) ok = write_chunk(file, "IDAT", zlib_stream, (uint32_t)stream_length);
    if (ok) ok = write_chunk(file, "IEND", NULL, 0);
    if (file && fclose(file) != 0) ok = false;
    free(zlib_stream);
    return ok ? SQUID_OK : SQUID_ERR_IO;
}
