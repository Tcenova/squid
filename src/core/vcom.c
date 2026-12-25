/*
 * SQUID: VCOM estimate from kick-back drift measurements (see squid_vcom.h).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_vcom.h"

#include <stddef.h>

/* Nearest integer, halves away from zero (lround without libm). */
static int round_to_int(double value) {
    return (int)(value < 0.0 ? value - 0.5 : value + 0.5);
}

squid_err_t squid_vcom_estimate_from_drifts(const squid_vcom_drift_point_t* points, int point_count,
                                        squid_vcom_estimate_t* estimate_out) {
    if (!points || !estimate_out || point_count < 2 || point_count > SQUID_VCOM_MAX_DRIFT_POINTS) {
        return SQUID_ERR_ARG;
    }
    double start_mean = 0.0;
    double drift_mean = 0.0;
    for (int index = 0; index < point_count; index++) {
        start_mean += points[index].start_millivolts;
        drift_mean += points[index].drift_millivolts;
    }
    start_mean /= point_count;
    drift_mean /= point_count;

    double start_spread = 0.0; /* sum of squared start deviations */
    double covariance = 0.0;   /* sum of start deviation times drift deviation */
    for (int index = 0; index < point_count; index++) {
        double start_deviation = points[index].start_millivolts - start_mean;
        start_spread += start_deviation * start_deviation;
        covariance += start_deviation * (points[index].drift_millivolts - drift_mean);
    }
    if (start_spread == 0.0) return SQUID_ERR_ARG;

    double slope = covariance / start_spread; /* drift mV per start mV */
    double intercept = drift_mean - slope * start_mean;
    /* Physically -1 < slope < 0: the backplane moves toward the kick-back
     * level and never past it. Anything else is noise or a broken reading. */
    if (!(slope < 0.0) || slope < -1.0) return SQUID_ERR_MEASUREMENT;

    double worst_residual = 0.0;
    for (int index = 0; index < point_count; index++) {
        double predicted = intercept + slope * points[index].start_millivolts;
        double residual = points[index].drift_millivolts - predicted;
        if (residual < 0.0) residual = -residual;
        if (residual > worst_residual) worst_residual = residual;
    }
    estimate_out->estimate_millivolts = round_to_int(-intercept / slope);
    estimate_out->slope_permille = round_to_int(slope * 1000.0);
    estimate_out->max_residual_millivolts = round_to_int(worst_residual);
    estimate_out->crossing_error_millivolts = round_to_int(worst_residual / -slope);
    return SQUID_OK;
}
