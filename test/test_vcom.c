/*
 * SQUID tests: VCOM estimate from kick-back drift points (src/core/vcom.c).
 * Expected numbers are worked out by hand in the comments.
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_vcom.h"
#include "test_framework.h"

/*
 * The drift test run on the Metalio Plus on 2026-12-20 (first_light, 150
 * floating frames): starts 1490 / 1800 / 2090 mV drifted +120 / +50 / 0 mV.
 *   start mean 1793.33, drift mean 56.67
 *   deviations: start -303.33 / 6.67 / 296.67, drift 63.33 / -6.67 / -56.67
 *   covariance -19211.1 - 44.4 - 16811.1 = -36066.7
 *   spread 92011.1 + 44.4 + 88011.1 = 180066.7
 *   slope -0.20030, intercept 56.67 + 0.20030 * 1793.33 = 415.87
 *   zero crossing 415.87 / 0.20030 = 2076 mV
 *   residuals: 1490: 120 - 117.43 = 2.57; 1800: 50 - 55.33 = -5.33;
 *              2090: 0 - (-2.75) = 2.75 -> worst 5
 */
static void test_plus_drift_run(void) {
    const squid_vcom_drift_point_t points[] = {{1490, 120}, {1800, 50}, {2090, 0}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_OK, squid_vcom_estimate_from_drifts(points, 3, &estimate));
    CHECK_EQUAL_INT(2076, estimate.estimate_millivolts);
    CHECK_EQUAL_INT(-200, estimate.slope_permille);
    CHECK_EQUAL_INT(5, estimate.max_residual_millivolts);
    CHECK_EQUAL_INT(27, estimate.crossing_error_millivolts); /* 5.33 / 0.2003 */
}

/* The same run with its last point read 40 mV too high: the residual stays
 * small, but the flatter line carries it far along the start-level axis. */
static void test_misread_point_shows_as_crossing_error(void) {
    const squid_vcom_drift_point_t points[] = {{1490, 120}, {1800, 50}, {2090, 40}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_OK, squid_vcom_estimate_from_drifts(points, 3, &estimate));
    CHECK(estimate.estimate_millivolts > 2250);
    CHECK(estimate.max_residual_millivolts < 30);
    CHECK(estimate.crossing_error_millivolts > 100);
}

/* Exact line: drift = 0.25 * (2000 - start). Zero at 2000, no residual. */
static void test_exact_line(void) {
    const squid_vcom_drift_point_t points[] = {{1600, 100}, {2000, 0}, {2400, -100}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_OK, squid_vcom_estimate_from_drifts(points, 3, &estimate));
    CHECK_EQUAL_INT(2000, estimate.estimate_millivolts);
    CHECK_EQUAL_INT(-250, estimate.slope_permille);
    CHECK_EQUAL_INT(0, estimate.max_residual_millivolts);
}

/* Two points are enough: (1500, +60), (1800, +30): slope -0.1, zero at 2100. */
static void test_two_points_extrapolate(void) {
    const squid_vcom_drift_point_t points[] = {{1500, 60}, {1800, 30}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_OK, squid_vcom_estimate_from_drifts(points, 2, &estimate));
    CHECK_EQUAL_INT(2100, estimate.estimate_millivolts);
    CHECK_EQUAL_INT(-100, estimate.slope_permille);
}

/* A rising line (drift grows with the start level) cannot be a kick-back
 * curve; neither can a flat one, or one steeper than -1 (overshoot). */
static void test_implausible_lines_are_rejected(void) {
    const squid_vcom_drift_point_t rising[] = {{1500, 0}, {2000, 50}};
    const squid_vcom_drift_point_t flat[] = {{1500, 20}, {2000, 20}};
    const squid_vcom_drift_point_t overshoot[] = {{1500, 600}, {2000, -100}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_ERR_MEASUREMENT, squid_vcom_estimate_from_drifts(rising, 2, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_MEASUREMENT, squid_vcom_estimate_from_drifts(flat, 2, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_MEASUREMENT, squid_vcom_estimate_from_drifts(overshoot, 2, &estimate));
}

static void test_rejects_bad_arguments(void) {
    const squid_vcom_drift_point_t same_start[] = {{1800, 10}, {1800, 20}};
    const squid_vcom_drift_point_t many[SQUID_VCOM_MAX_DRIFT_POINTS + 1] = {{0, 0}};
    squid_vcom_estimate_t estimate;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_vcom_estimate_from_drifts(same_start, 1, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_vcom_estimate_from_drifts(same_start, 2, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_vcom_estimate_from_drifts(many, SQUID_VCOM_MAX_DRIFT_POINTS + 1, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_vcom_estimate_from_drifts(NULL, 2, &estimate));
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_vcom_estimate_from_drifts(same_start, 2, NULL));
}

int main(void) {
    printf("test_vcom\n");
    RUN_TEST(test_plus_drift_run);
    RUN_TEST(test_misread_point_shows_as_crossing_error);
    RUN_TEST(test_exact_line);
    RUN_TEST(test_two_points_extrapolate);
    RUN_TEST(test_implausible_lines_are_rejected);
    RUN_TEST(test_rejects_bad_arguments);
    return test_summary();
}
