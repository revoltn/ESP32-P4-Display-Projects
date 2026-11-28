/*
 * PC tests: a minimal test harness. SPDX-License-Identifier: MIT
 */
#ifndef BCTEST_H
#define BCTEST_H

#include <stdio.h>
#include <string.h>

extern int bct_checks;

void bct_fail(const char *file, int line, const char *expr);
void bct_fail_eq(const char *file, int line, const char *a, const char *b, long long va, long long vb);
void bct_fail_str(const char *file, int line, const char *a, const char *b, const char *va, const char *vb);
void bct_run(const char *name, void (*fn)(void));

#define CHECK(c) \
    do { bct_checks++; if (!(c)) { bct_fail(__FILE__, __LINE__, #c); } } while (0)

#define CHECK_EQ(a, b) \
    do { long long bct_a = (long long)(a), bct_b = (long long)(b); bct_checks++; \
         if (bct_a != bct_b) { bct_fail_eq(__FILE__, __LINE__, #a, #b, bct_a, bct_b); } } while (0)

#define CHECK_STR(a, b) \
    do { const char *bct_a = (a), *bct_b = (b); bct_checks++; \
         if (strcmp(bct_a, bct_b) != 0) { bct_fail_str(__FILE__, __LINE__, #a, #b, bct_a, bct_b); } } while (0)

/* Like CHECK, but leaves the test when it fails (what follows would crash). */
#define REQUIRE(c) \
    do { bct_checks++; if (!(c)) { bct_fail(__FILE__, __LINE__, #c); return; } } while (0)

#define RUN(fn) bct_run(#fn, fn)

typedef struct {
    const char *name;
    void (*fn)(void);
} bct_suite_t;

/* Defined by each test program: its suites, ended by { NULL, NULL }. */
extern const bct_suite_t bct_suites[];

#endif /* BCTEST_H */
