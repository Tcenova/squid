/*
 * squid: a very small unit-test framework for the host tests.
 *
 * Usage:
 *   static void test_something(void) { CHECK(1 + 1 == 2); CHECK_EQUAL_INT(4, 2 * 2); }
 *   int main(void) { RUN_TEST(test_something); return test_summary(); }
 *
 * A failed check prints its file, line and expression and the test keeps
 * running, so one run shows every failure. test_summary() returns the process
 * exit code (0 when everything passed), which is what ctest looks at.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdio.h>
#include <stdlib.h>

static int test_checks_run;
static int test_checks_failed;
static int test_cases_failed;

#define CHECK(condition)                                                              \
    do {                                                                              \
        test_checks_run++;                                                            \
        if (!(condition)) {                                                           \
            test_checks_failed++;                                                     \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);           \
        }                                                                             \
    } while (0)

#define CHECK_EQUAL_INT(expected, actual)                                             \
    do {                                                                              \
        long long expected_value = (long long)(expected);                             \
        long long actual_value = (long long)(actual);                                 \
        test_checks_run++;                                                            \
        if (expected_value != actual_value) {                                         \
            test_checks_failed++;                                                     \
            printf("    FAIL %s:%d: %s == %s (expected %lld, got %lld)\n", __FILE__,  \
                   __LINE__, #expected, #actual, expected_value, actual_value);       \
        }                                                                             \
    } while (0)

#define RUN_TEST(test_function)                                                       \
    do {                                                                              \
        int failures_before = test_checks_failed;                                     \
        printf("  %s\n", #test_function);                                             \
        test_function();                                                              \
        if (test_checks_failed != failures_before) test_cases_failed++;               \
    } while (0)

static inline int test_summary(void) {
    printf("%d checks, %d failed, %d test cases failed\n", test_checks_run, test_checks_failed,
           test_cases_failed);
    return test_checks_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* Deterministic pseudo-random numbers (xorshift32) so failures reproduce. */
static unsigned test_random_state = 2463534242u;
static inline unsigned test_random(void) {
    test_random_state ^= test_random_state << 13;
    test_random_state ^= test_random_state >> 17;
    test_random_state ^= test_random_state << 5;
    return test_random_state;
}
