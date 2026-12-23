/** @file
 * squid: common types shared by every module.
 *
 * Glossary of panel signal names used throughout the library (they are the
 * names printed on e-paper datasheets, so the code keeps them):
 *   XCL   source-driver pixel clock: one bus word per rising edge
 *   XSTL  source-driver start pulse: low while a row's data is on the bus
 *   XLE   source-driver latch enable: latches the shifted row into the outputs
 *   XOE   source-driver output enable
 *   CKV   gate-driver clock: advances the gate driver to the next row
 *   SPV   gate-driver start pulse (also called STV): marks the first row of a frame
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Result code returned by every fallible squid function. */
typedef enum {
    SQUID_OK = 0,
    SQUID_ERR_ARG,       /**< an argument is NULL, out of range or inconsistent */
    SQUID_ERR_NO_MEM,    /**< a memory allocation failed */
    SQUID_ERR_NOT_FOUND, /**< the waveform has no table for the requested mode, or the
                              table cannot reach a requested gray level */
    SQUID_ERR_TIMING,    /**< the derived timing violates a panel limit */
    SQUID_ERR_SINK,      /**< the frame sink (hardware scan or simulator) reported a failure */
    SQUID_ERR_IO,        /**< a file could not be written, or a bus transfer failed */
    SQUID_ERR_STATE,     /**< not allowed now (for example: the panel is not powered) */
    SQUID_ERR_MEASUREMENT, /**< a measurement finished but its result is not plausible */
    SQUID_ERR_POWER,     /**< panel power is off or faulted (the board has switched it off) */
    SQUID_ERR_UNSUPPORTED, /**< this build has no such feature (for example: the scan backend on
                                a chip it is not written for) */
} squid_err_t;

/** A rectangle in panel pixels. The right and bottom edges are exclusive. */
typedef struct {
    int left;   /**< first column */
    int top;    /**< first row */
    int width;  /**< columns */
    int height; /**< rows */
} squid_rect_t;

/**
 * Drive code: what one pixel's source-driver output does during one frame.
 * Two bits per pixel, with the same meaning as in the epdiy waveform tables.
 * The fourth value (3) is not produced by squid; panels treat it as hold.
 */
enum {
    SQUID_DRIVE_HOLD = 0,           /**< no voltage: the pixel keeps its state */
    SQUID_DRIVE_TOWARD_BLACK = 1,   /**< one push toward black */
    SQUID_DRIVE_TOWARD_WHITE = 2,   /**< one push toward white */
};

/**
 * How four 2-bit drive codes are packed into one byte on the 8-bit data bus.
 * The order is fixed by how the board wires the bus to the source drivers,
 * so it is a configuration parameter, not a property of the chip.
 */
typedef enum {
    /** byte = code0 | code1 << 2 | code2 << 4 | code3 << 6 */
    SQUID_PACKING_FIRST_PIXEL_LOW_BITS = 0,
    /** byte = code0 << 6 | code1 << 4 | code2 << 2 | code3   (the tested ESP32-S31 board) */
    SQUID_PACKING_FIRST_PIXEL_HIGH_BITS = 1,
} squid_code_packing_t;

/**
 * @name Gray levels
 * Gray levels in 4-bit images (target images and the glass state): two pixels
 * per byte, the even-numbered pixel in the LOW nibble, 0 = black, 15 = white.
 * This is the epdiy convention, and the waveform tables are indexed by it.
 * @{
 */
#define SQUID_LEVEL_BLACK 0  /**< darkest gray level */
#define SQUID_LEVEL_WHITE 15 /**< lightest gray level */
#define SQUID_LEVEL_COUNT 16 /**< gray levels in a 4-bit image */
/** @} */

#ifdef __cplusplus
}
#endif
