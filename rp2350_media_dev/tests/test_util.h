/* Minimal host test harness: no framework, no dependencies. */
#ifndef TEST_UTIL_H
#define TEST_UTIL_H

#include <stdio.h>

static int tests_run;
static int tests_failed;

#define CHECK(cond)                                                          \
    do {                                                                     \
        tests_run++;                                                         \
        if (!(cond)) {                                                       \
            tests_failed++;                                                  \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        tests_run++;                                                         \
        long long a_ = (long long)(a);                                        \
        long long b_ = (long long)(b);                                        \
        if (a_ != b_) {                                                      \
            tests_failed++;                                                  \
            printf("  FAIL %s:%d: %s == %s (%lld vs %lld)\n",                \
                   __FILE__, __LINE__, #a, #b, a_, b_);                      \
        }                                                                    \
    } while (0)

#define CHECK_STR_EQ(a, b)                                                   \
    do {                                                                     \
        tests_run++;                                                         \
        if (strcmp((a), (b)) != 0) {                                         \
            tests_failed++;                                                  \
            printf("  FAIL %s:%d: \"%s\" == \"%s\"\n",                       \
                   __FILE__, __LINE__, (a), (b));                            \
        }                                                                    \
    } while (0)

#define TEST_REPORT(name)                                                    \
    do {                                                                     \
        printf("%-20s %3d checks, %d failed\n", (name), tests_run,           \
               tests_failed);                                                \
        return tests_failed ? 1 : 0;                                         \
    } while (0)

#endif
