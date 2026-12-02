#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
static void check(int condition, const char *message) {
    if (!condition) { puts(message); _exit(1); }
}
static long nanoseconds(struct timespec t) {
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

int main(void) {
    // Raw x86-64 gettimeofday ABI, independent of the libc wrapper.
    struct { long sec, usec; } tv;
    struct { int minuteswest, dsttime; } tz = {123, 456};
    struct timespec before, after;
    check(clock_gettime(CLOCK_REALTIME, &before) == 0, "realtime before FAIL");
    check(__syscall(96, (long)&tv, (long)&tz, 0, 0, 0, 0) == 0, "gettimeofday FAIL");
    check(clock_gettime(CLOCK_REALTIME, &after) == 0, "realtime after FAIL");
    long us = tv.sec * 1000000L + tv.usec;
    check(tv.usec >= 0 && tv.usec < 1000000 &&
          us >= nanoseconds(before) / 1000 && us <= nanoseconds(after) / 1000,
          "gettimeofday consistency FAIL");
    check(tz.minuteswest == 0 && tz.dsttime == 0, "timezone FAIL");
    check(__syscall(96, 0, 0, 0, 0, 0, 0) == 0, "null time FAIL");
    tz.minuteswest = 123;
    check(__syscall(96, 0, (long)&tz, 0, 0, 0, 0) == 0 && tz.minuteswest == 0,
          "timezone only FAIL");
    check(__syscall(96, 1, 0, 0, 0, 0, 0) == -EFAULT, "time EFAULT FAIL");
    check(__syscall(96, 0, 1, 0, 0, 0, 0) == -EFAULT, "timezone EFAULT FAIL");
    puts("gettimeofday ok");
    return 0;
}
