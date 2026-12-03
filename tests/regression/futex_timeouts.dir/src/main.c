#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/futex.h>
#include <time.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
static uint32_t word;
static void check(int condition, const char *message) {
    if (!condition) { puts(message); _exit(1); }
}
static long ns(struct timespec t) {
    return t.tv_sec * 1000000000L + t.tv_nsec;
}
static struct timespec from_ns(long n) {
    return (struct timespec){n / 1000000000L, n % 1000000000L};
}
static struct timespec now(clockid_t clock) {
    struct timespec t;
    check(clock_gettime(clock, &t) == 0, "clock FAIL");
    return t;
}
static long wait_word(int op, const struct timespec *timeout, unsigned bits) {
    return __syscall(SYS_futex, (long)&word, op, 0, (long)timeout, 0, bits);
}
static long wake_word(int op, unsigned bits) {
    return __syscall(SYS_futex, (long)&word, op, 1, 0, 0, bits);
}
static void test_deadlines(void) {
    struct timespec relative = {0, 10000000};
    long start = ns(now(CLOCK_MONOTONIC));
    check(wait_word(FUTEX_WAIT_PRIVATE, &relative, 0) == -ETIMEDOUT,
          "relative timeout FAIL");
    check(ns(now(CLOCK_MONOTONIC)) >= start + ns(relative), "relative early FAIL");
    for (int realtime = 0; realtime < 2; ++realtime) {
        clockid_t clock = realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC;
        struct timespec deadline = from_ns(ns(now(clock)) + 10000000L);
        int op = FUTEX_WAIT_BITSET_PRIVATE | (realtime ? FUTEX_CLOCK_REALTIME : 0);
        check(wait_word(op, &deadline, 2) == -ETIMEDOUT, "absolute timeout FAIL");
        check(ns(now(clock)) >= ns(deadline), "absolute early FAIL");
    }
    check(wake_word(FUTEX_WAKE_PRIVATE, 0) == 0, "expired waiter retained FAIL");
    const struct timespec invalid[] = {{-1, 0}, {0, -1}, {0, 1000000000}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        check(wait_word(FUTEX_WAIT_PRIVATE, &invalid[i], 0) == -EINVAL,
              "invalid timeout FAIL");
    check(wait_word(FUTEX_WAIT_PRIVATE, (void*)1, 0) == -EFAULT, "timeout pointer FAIL");
    check(wait_word(FUTEX_WAIT_BITSET_PRIVATE, 0, 0) == -EINVAL, "wait bitset FAIL");
    check(wake_word(FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 0) == -EINVAL, "wake bitset FAIL");
    struct timespec expired = {0, 0};
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 1,
                    (long)&expired, 0, 0) == -EAGAIN, "mismatch before timeout FAIL");
    puts("futex deadlines ok");
}

struct job {
    int mode, ready;
    struct timespec deadline;
    long result, ended;
};
static void *waiter(void *argument) {
    struct job *j = argument;
    clockid_t clock = j->mode == 2 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    j->deadline = from_ns(ns(now(clock)) + 20000000L);
    struct timespec timeout = j->mode == 0 ? (struct timespec){0, 20000000} : j->deadline;
    int op = j->mode == 0 ? FUTEX_WAIT_PRIVATE : FUTEX_WAIT_BITSET_PRIVATE;
    if (j->mode == 2) op |= FUTEX_CLOCK_REALTIME;
    __atomic_store_n(&j->ready, 1, __ATOMIC_RELEASE);
    j->result = wait_word(op, &timeout, 2);
    j->ended = ns(now(clock));
    return 0;
}
static void test_wake_races(void) {
    unsigned woke_total = 0, expired_total = 0;
    for (int mode = 0; mode < 3; ++mode) {
        for (int i = 0; i < 12; ++i) {
            struct job job = {.mode = mode};
            pthread_t thread;
            check(pthread_create(&thread, waiter, &job) == 0, "create FAIL");
            while (!__atomic_load_n(&job.ready, __ATOMIC_ACQUIRE)) sched_yield();
            clockid_t clock = mode == 2 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
            // Alternate before, at, and after the deadline. Either contender may
            // win at the boundary; the wake count must agree with the result.
            struct timespec wake_at = from_ns(ns(job.deadline) + (i % 3 - 1) * 10000000L);
            check(clock_nanosleep(clock, TIMER_ABSTIME, &wake_at, 0) == 0, "wake sleep FAIL");
            if (mode != 0)
                check(wake_word(FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1) == 0,
                      "nonmatching wake FAIL");
            long woke = wake_word(mode == 0 ? FUTEX_WAKE_PRIVATE :
                                  FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 2);
            check(pthread_join(thread, 0) == 0, "join FAIL");
            check((woke == 1 && job.result == 0) ||
                  (woke == 0 && job.result == -ETIMEDOUT), "wake timeout race FAIL");
            if (job.result == -ETIMEDOUT) {
                check(job.ended >= ns(job.deadline), "race timeout early FAIL");
                ++expired_total;
            } else ++woke_total;
            check(wake_word(FUTEX_WAKE_PRIVATE, 0) == 0, "stale waiter FAIL");
        }
    }
    check(woke_total && expired_total, "both outcomes required FAIL");
    puts("futex wake timeout races ok");
}
int main(void) {
    test_deadlines();
    test_wake_races();
    return 0;
}
