/* Minimal test harness: one executable per test file, non-zero exit on failure. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int t_run, t_failed;

#define CHECK(cond) do { t_run++; if (!(cond)) { t_failed++; \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); t_run++; \
    if (_a != _b) { t_failed++; \
    fprintf(stderr, "%s:%d: %s == %lld, expected %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); t_run++; \
    if (strcmp(_a, _b) != 0) { t_failed++; \
    fprintf(stderr, "%s:%d: %s == \"%s\", expected \"%s\"\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define CHECK_MEM(a, b, n) do { t_run++; if (memcmp((a), (b), (n)) != 0) { t_failed++; \
    fprintf(stderr, "%s:%d: memory %s != %s (%zu bytes)\n", __FILE__, __LINE__, #a, #b, (size_t)(n)); } } while (0)

#define RUN(fn) do { fprintf(stderr, "  %s\n", #fn); fn(); } while (0)

#define TEST_MAIN(body) int t_run = 0, t_failed = 0; \
    int main(void) { body; fprintf(stderr, "%d checks, %d failed\n", t_run, t_failed); return t_failed ? 1 : 0; }
