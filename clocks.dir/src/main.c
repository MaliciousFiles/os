#include <errno.h>
#include <stdio.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
static void check(int condition, const char *message) {
    if (!condition) { puts(message); _exit(1); }
}
static long nanoseconds(struct timespec t) {
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

static struct timespec add_ms(struct timespec t, long ms) {
    t.tv_nsec += ms * 1000000L;
    t.tv_sec += t.tv_nsec / 1000000000L;
    t.tv_nsec %= 1000000000L;
    return t;
}
static volatile sig_atomic_t alarm_seen;
static void alarm_handler(int sig) { alarm_seen = sig == SIGALRM; }

static void test_interfaces(void) {
    struct timeval tv;
    struct timezone tz = {123, 456};
    struct timespec before, after;
    check(clock_gettime(CLOCK_REALTIME, &before) == 0 &&
          gettimeofday(&tv, &tz) == 0 && clock_gettime(CLOCK_REALTIME, &after) == 0,
          "time wrappers FAIL");
    long us = tv.tv_sec * 1000000L + tv.tv_usec;
    check(us >= nanoseconds(before) / 1000 && us <= nanoseconds(after) / 1000 &&
          tz.tz_minuteswest == 0 && tz.tz_dsttime == 0, "time wrapper values FAIL");
    check(gettimeofday((void*)1, 0) == -1 && errno == EFAULT, "time wrapper error FAIL");
    const clockid_t clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_BOOTTIME};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
        struct timespec resolution;
        check(clock_getres(clocks[i], &resolution) == 0 && resolution.tv_sec == 0 &&
              resolution.tv_nsec > 0 && resolution.tv_nsec < 1000000000L,
              "clock resolution FAIL");
        check(clock_getres(clocks[i], 0) == 0, "null resolution FAIL");
        check(clock_gettime(clocks[i], &before) == 0 &&
              clock_gettime(clocks[i], &after) == 0 &&
              before.tv_nsec >= 0 && before.tv_nsec < 1000000000L &&
              after.tv_nsec >= 0 && after.tv_nsec < 1000000000L &&
              nanoseconds(after) >= nanoseconds(before), "clock progression FAIL");
    }
    check(clock_gettime(-1, &before) == -1 && errno == EINVAL, "clock id FAIL");
    check(clock_gettime(CLOCK_MONOTONIC, (void*)1) == -1 && errno == EFAULT, "clock pointer FAIL");
    check(clock_getres(-1, 0) == -1 && errno == EINVAL, "resolution id FAIL");
    check(clock_getres(CLOCK_MONOTONIC, (void*)1) == -1 && errno == EFAULT, "resolution pointer FAIL");
    puts("clock interfaces ok");
}

static void test_sleep(void) {
    struct timespec request = {0, 20000000}, before, after;
    errno = EDOM;
    check(clock_gettime(CLOCK_MONOTONIC, &before) == 0 &&
          clock_nanosleep(CLOCK_MONOTONIC, 0, &request, 0) == 0 &&
          clock_gettime(CLOCK_MONOTONIC, &after) == 0 && errno == EDOM,
          "relative sleep FAIL");
    check(nanoseconds(after) - nanoseconds(before) >= 20000000, "relative early FAIL");
    const clockid_t clocks[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
        check(clock_gettime(clocks[i], &before) == 0, "absolute clock FAIL");
        request = add_ms(before, 20);
        struct timespec remaining = {123, 456};
        check(clock_nanosleep(clocks[i], TIMER_ABSTIME, &request, &remaining) == 0 &&
              clock_gettime(clocks[i], &after) == 0 &&
              nanoseconds(after) >= nanoseconds(request), "absolute sleep FAIL");
        check(remaining.tv_sec == 123 && remaining.tv_nsec == 456, "absolute remaining FAIL");
    }
    request = (struct timespec){0, 0};
    check(clock_nanosleep(CLOCK_MONOTONIC, 0, &request, 0) == 0 &&
          clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &request, (void*)1) == 0,
          "zero or past sleep FAIL");
    errno = EDOM;
    check(clock_nanosleep(-1, 0, &request, 0) == EINVAL && errno == EDOM, "sleep clock FAIL");
    check(clock_nanosleep(CLOCK_MONOTONIC, 2, &request, 0) == EINVAL && errno == EDOM, "sleep flags FAIL");
    check(clock_nanosleep(CLOCK_MONOTONIC, 0, (void*)1, 0) == EFAULT && errno == EDOM, "sleep pointer FAIL");
    const struct timespec invalid[] = {{-1, 0}, {0, -1}, {0, 1000000000}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        check(clock_nanosleep(CLOCK_MONOTONIC, 0, &invalid[i], 0) == EINVAL && errno == EDOM,
              "sleep timespec FAIL");
    struct sigaction action = {.sa_handler = alarm_handler, .sa_flags = SA_RESTART};
    check(sigaction(SIGALRM, &action, 0) == 0, "sleep action FAIL");
    request = (struct timespec){3, 0};
    struct timespec remaining = {0};
    alarm(1);
    errno = EDOM;
    check(clock_nanosleep(CLOCK_MONOTONIC, 0, &request, &remaining) == EINTR &&
          errno == EDOM && alarm_seen && nanoseconds(remaining) > 0 &&
          nanoseconds(remaining) <= nanoseconds(request), "sleep interruption FAIL");
    puts("clock sleeps ok");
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
    test_interfaces();
    test_sleep();
    return 0;
}
