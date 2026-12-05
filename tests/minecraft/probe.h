#pragma once
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <string.h>

/* Raw Linux x86-64 results: distinguish ENOSYS from wrong semantics. */
extern long __syscall(long, long, long, long, long, long, long);
#define RAW(n,a,b,c,d,e,f) __syscall(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
static int failures;
static inline void probe_check(const char *name, int ok) {
    const char *prefix = ok ? "PASS " : "FAIL ";
    write(1, prefix, 5);
    puts(name);
    failures += !ok;
}
static inline void number(long n) {
    char digits[24]; int i = 24;
    unsigned long v = n < 0 ? -(unsigned long)n : n;
    do { digits[--i] = '0' + v % 10; v /= 10; } while (v);
    if (n < 0) digits[--i] = '-';
    write(1, digits + i, 24 - i);
}
static inline void detail(const char *name, long observed, long expected) {
    write(1, "DETAIL ", 7); write(1, name, strlen(name));
    write(1, " result=", 8); number(observed);
    write(1, " expected=", 10); number(expected); write(1, "\n", 1);
}
#define CHECK(name, expression) probe_check(name, !!(expression))
#define RESULT(name, expression, expected) do { \
    long observed = (expression); \
    CHECK(name, observed == (expected)); \
    if (observed != (expected)) detail(name, observed, (long)(expected)); \
} while (0)
#define DEFER(name) puts("DEFER " name)
static int finish(void) { puts("COMPLETE"); return failures != 0; }
