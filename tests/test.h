/*
 * test.h — a nine-line test framework.
 *
 * There is no reason to pull in a testing library for this project. A
 * counter, a macro, and a non-zero exit code do everything CI needs.
 */

#ifndef MINISSD_TEST_H
#define MINISSD_TEST_H

#include <stdio.h>

static int tests_run = 0;
static int tests_failed = 0;
static const char *current_case = "(none)";

#define TEST_CASE(name)                                                     \
    do { current_case = (name); printf("\n-- %s\n", (name)); } while (0)

#define CHECK(cond)                                                         \
    do {                                                                    \
        tests_run++;                                                        \
        if (!(cond)) {                                                      \
            tests_failed++;                                                 \
            printf("   FAIL  %s:%d  in %s\n         %s\n",                  \
                   __FILE__, __LINE__, current_case, #cond);                \
        }                                                                   \
    } while (0)

/* Same as CHECK but prints the two status codes when they differ, which is
 * the difference between "something broke" and "I know what broke". */
#define CHECK_STATUS(got, want)                                             \
    do {                                                                    \
        nand_status g_ = (got), w_ = (want);                                \
        tests_run++;                                                        \
        if (g_ != w_) {                                                     \
            tests_failed++;                                                 \
            printf("   FAIL  %s:%d  in %s\n"                                \
                   "         got  '%s'\n         want '%s'\n",              \
                   __FILE__, __LINE__, current_case,                        \
                   nand_strerror(g_), nand_strerror(w_));                   \
        }                                                                   \
    } while (0)

/* Same idea for FTL status codes. The two enums are separate types, so they
 * get separate macros rather than one that silently converts between them. */
#define CHECK_FTL(got, want)                                                \
    do {                                                                    \
        ftl_status g_ = (got), w_ = (want);                                 \
        tests_run++;                                                        \
        if (g_ != w_) {                                                     \
            tests_failed++;                                                 \
            printf("   FAIL  %s:%d  in %s\n"                                \
                   "         got  '%s'\n         want '%s'\n",              \
                   __FILE__, __LINE__, current_case,                        \
                   ftl_strerror(g_), ftl_strerror(w_));                     \
        }                                                                   \
    } while (0)

/* Walk every structure and confirm they still agree with each other. */
#define CHECK_CONSISTENT_MAP(f)                                             \
    do {                                                                    \
        int v_ = ftl_check((f), stdout);                                    \
        tests_run++;                                                        \
        if (v_ != 0) {                                                      \
            tests_failed++;                                                 \
            printf("   FAIL  %s:%d  in %s\n"                                \
                   "         ftl_check found %d inconsistencies\n",         \
                   __FILE__, __LINE__, current_case, v_);                   \
        }                                                                   \
    } while (0)

#define TEST_REPORT()                                                       \
    do {                                                                    \
        printf("\n%s: %d checks, %d failed\n",                              \
               tests_failed ? "FAILED" : "PASSED",                          \
               tests_run, tests_failed);                                    \
    } while (0)

#endif /* MINISSD_TEST_H */
