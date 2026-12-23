/** @file
 * squid: VCOM estimate from kick-back drift measurements.
 *
 * Why: an E Ink panel's VCOM is set per panel at the factory ("assigned
 * value", usually printed on the flex cable). Panel datasheets ask for it to be
 * met closely (the ED047TC1's: within +-0.1 V). A board that does not store it
 * anywhere readable (the tested board does not) has to measure it.
 *
 * How (TPS65185 kick-back measurement, see squid_tps65185.h): drive VCOM at a
 * start level, let the backplane charge to it, then float the VCOM pin while
 * scanning null frames. Each gate pulse kicks the floating backplane a little
 * toward the panel's own kick-back level, so after a fixed number of frames it
 * has drifted by
 *
 *     drift = (kickback - start) * (1 - exp(-frames / tau))
 *
 * For a fixed frame count that is a straight line in the start level,
 * drift = intercept + slope * start, with slope = -(1 - exp(-frames / tau)).
 * Where the line crosses zero drift is the kick-back level, the panel's VCOM.
 * A single long float would get there too, but the backplane settles slowly
 * (tau is seconds) and leaks, so fitting a few short floats is faster and does
 * not depend on waiting for the end of the curve.
 *
 * This file only does the arithmetic; it runs on the host for tests.
 * SPDX-License-Identifier: MIT
 */
#ifndef SQUID_VCOM_H
#define SQUID_VCOM_H

#include "squid/squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Most drift points squid_vcom_estimate_from_drifts takes. */
#define SQUID_VCOM_MAX_DRIFT_POINTS 8

/** One float: where the backplane started and how far it moved. */
typedef struct {
    int start_millivolts; /**< measured right after charging, as a VCOM magnitude */
    int drift_millivolts; /**< after floating minus start; positive = toward a larger magnitude */
} squid_vcom_drift_point_t;

/** The fitted line and its zero crossing. */
typedef struct {
    int estimate_millivolts;     /**< zero-drift level: the panel's VCOM magnitude */
    int slope_permille;          /**< drift per volt of start level, x1000 (negative) */
    int max_residual_millivolts; /**< worst distance of a point from the fitted line, in drift */
    /** The same distance along the start-level axis (residual / |slope|): how
     * far off the crossing would be if that point were right and the line's
     * slope kept. The flatter the line, the more a misread point moves the
     * estimate, so this, not the residual, says how far to trust it. */
    int crossing_error_millivolts;
} squid_vcom_estimate_t;

/**
 * Least-squares line through the points, and its zero crossing.
 * SQUID_ERR_ARG: fewer than 2 or more than SQUID_VCOM_MAX_DRIFT_POINTS points, or
 * all start levels equal. SQUID_ERR_MEASUREMENT: the line does not fall (the
 * drift must shrink as the start level rises, by at most 1 V per volt) so it
 * has no meaningful crossing. Range and residual limits are the caller's
 * decision; they are reported, not checked.
 */
squid_err_t squid_vcom_estimate_from_drifts(const squid_vcom_drift_point_t* points, int point_count,
                                        squid_vcom_estimate_t* estimate_out);

#ifdef __cplusplus
}
#endif

#endif /* SQUID_VCOM_H */
