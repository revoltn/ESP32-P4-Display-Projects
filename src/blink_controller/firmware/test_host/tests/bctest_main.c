/*
 * PC tests: runner. Usage: <program> [suite ...]   (no argument = every suite)
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "bctest.h"

int bct_checks;
static int s_failed_checks;
static int s_tests, s_failed_tests;
static int s_fail_mark;
static const char *s_current = "";

void bct_fail(const char *file, int line, const char *expr)
{
    s_failed_checks++;
    printf("  FAIL %s:%d [%s]: %s\n", file, line, s_current, expr);
}

void bct_fail_eq(const char *file, int line, const char *a, const char *b, long long va, long long vb)
{
    s_failed_checks++;
    printf("  FAIL %s:%d [%s]: %s == %s  (%lld vs %lld)\n", file, line, s_current, a, b, va, vb);
}

void bct_fail_str(const char *file, int line, const char *a, const char *b, const char *va, const char *vb)
{
    s_failed_checks++;
    printf("  FAIL %s:%d [%s]: %s == %s  (\"%s\" vs \"%s\")\n", file, line, s_current, a, b, va, vb);
}

void bct_run(const char *name, void (*fn)(void))
{
    s_current = name;
    s_fail_mark = s_failed_checks;
    s_tests++;
    fn();
    if (s_failed_checks != s_fail_mark) {
        s_failed_tests++;
    }
    s_current = "";
}

int main(int argc, char **argv)
{
    int ran = 0;

    for (const bct_suite_t *s = bct_suites; s->name != NULL; s++) {
        int wanted = argc < 2;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], s->name) == 0) {
                wanted = 1;
            }
        }
        if (!wanted) {
            continue;
        }
        int t0 = s_tests, c0 = bct_checks, f0 = s_failed_tests;
        s->fn();
        printf("suite %-12s %3d tests, %5d checks, %d failed\n", s->name, s_tests - t0,
               bct_checks - c0, s_failed_tests - f0);
        ran++;
    }
    if (ran == 0) {
        printf("no such suite\n");
        return 2;
    }
    printf("TOTAL: %d suites, %d tests, %d checks, %d failed tests\n", ran, s_tests, bct_checks,
           s_failed_tests);
    return s_failed_tests == 0 ? 0 : 1;
}
