#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/futex.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
static unsigned signals;
static uint32_t word;
static void check(int condition, const char *name) {
    if (!condition) { puts(name); _exit(1); }
}
static void handler(int sig) {
    if (sig == SIGUSR1 || sig == SIGALRM) __atomic_add_fetch(&signals, 1, __ATOMIC_RELAXED);
}
static void mask(int how, unsigned long bits) {
    check(__syscall(SYS_rt_sigprocmask, how, (long)&bits, 0, 8, 0, 0) == 0, "mask FAIL");
}
struct job {
    int kind, fd, blocked;
    int ready, done, tid;
    long result;
    struct timespec remaining;
};
static void *worker(void *argument) {
    struct job *j = argument;
    j->tid = gettid();
    if (!j->blocked) mask(1, 1UL << (SIGUSR1 - 1));
    __atomic_store_n(&j->ready, 1, __ATOMIC_RELEASE);
    if (j->kind == 0) j->result = __syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
    else if (j->kind == 1) {
        struct timespec request = {5, 0};
        j->result = __syscall(SYS_nanosleep, (long)&request, (long)&j->remaining, 0, 0, 0, 0);
    } else if (j->kind == 2) {
        char byte;
        j->result = __syscall(SYS_read, j->fd, (long)&byte, 1, 0, 0, 0);
    } else if (j->kind == 3) {
        struct timespec timeout = {0, 50000000};
        j->result = __syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 0, (long)&timeout, 0, 0);
        mask(1, 1UL << (SIGUSR1 - 1));
    } else if (j->kind == 4) {
        j->result = __syscall(SYS_futex, (long)&word, FUTEX_WAIT_BITSET_PRIVATE, 0, 0, 0, 2);
    } else if (j->kind == 6) {
        struct timespec timeout = {0, 200000000};
        j->result = __syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 0, (long)&timeout, 0, 0);
    } else if (j->kind == 5) {
        struct timespec request = {5, 0};
        j->result = __syscall(230, 1, 0, (long)&request, (long)&j->remaining, 0, 0);
    }
    __atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void start(pthread_t *thread, struct job *job) {
    check(pthread_create(thread, worker, job) == 0, "create FAIL");
    while (!__atomic_load_n(&job->ready, __ATOMIC_ACQUIRE)) sched_yield();
    usleep(10000);
}
static void send(struct job *job) {
    check(__syscall(SYS_tgkill, getpid(), job->tid, SIGUSR1, 0, 0, 0) == 0, "tgkill FAIL");
}
static void join(pthread_t thread) { check(pthread_join(thread, 0) == 0, "join FAIL"); }
int main(void) {
    struct sigaction action = {.sa_handler = handler};
    check(sigaction(SIGUSR1, &action, 0) == 0 && sigaction(SIGALRM, &action, 0) == 0, "action FAIL");
    mask(0, 1UL << (SIGUSR1 - 1));
    for (int kind = 0; kind < 3; ++kind) {
        int fds[2];
        check(pipe(fds) == 0, "pipe FAIL");
        struct job job = {.kind = kind, .fd = fds[0]};
        pthread_t thread;
        start(&thread, &job);
        send(&job);
        join(thread);
        check(job.result == -EINTR, "interrupt result FAIL");
        if (kind == 1) check(job.remaining.tv_sec >= 3 && job.remaining.tv_sec <= 5, "remaining FAIL");
        close(fds[0]); close(fds[1]);
    }
    struct job clock_job = {.kind = 5};
    pthread_t clock_thread;
    start(&clock_thread, &clock_job);
    send(&clock_job);
    join(clock_thread);
    check(clock_job.result == -EINTR && clock_job.remaining.tv_sec >= 3, "clock sleep interrupt FAIL");
    puts("futex sleep pipe EINTR ok");
    struct job blocked = {.kind = 3, .blocked = 1};
    pthread_t thread;
    start(&thread, &blocked);
    unsigned before = __atomic_load_n(&signals, __ATOMIC_RELAXED);
    send(&blocked);
    join(thread);
    check(blocked.result == -ETIMEDOUT && signals == before + 1, "blocked signal FAIL");
    action.sa_handler = SIG_IGN;
    check(sigaction(SIGUSR1, &action, 0) == 0, "ignore action FAIL");
    struct job ignored = {.kind = 3};
    start(&thread, &ignored);
    send(&ignored);
    join(thread);
    check(ignored.result == -ETIMEDOUT, "ignored signal FAIL");
    action.sa_handler = handler;
    check(sigaction(SIGUSR1, &action, 0) == 0, "restore action FAIL");
    puts("blocked ignored signals ok");
    int fds[2];
    check(pipe(fds) == 0, "readers pipe FAIL");
    struct job readers[2] = {{.kind = 2, .fd = fds[0]}, {.kind = 2, .fd = fds[0]}};
    pthread_t threads[2];
    start(&threads[0], &readers[0]); start(&threads[1], &readers[1]);
    send(&readers[1]); join(threads[1]);
    check(readers[1].result == -EINTR, "second reader interrupt FAIL");
    check(write(fds[1], "x", 1) == 1, "reader release FAIL");
    join(threads[0]);
    check(readers[0].result == 1, "first reader result FAIL");
    close(fds[0]); close(fds[1]);
    struct job process_waiters[2] = {{.kind = 0}, {.kind = 0}};
    start(&threads[0], &process_waiters[0]); start(&threads[1], &process_waiters[1]);
    check(kill(getpid(), SIGUSR1) == 0, "process signal FAIL");
    while (!__atomic_load_n(&process_waiters[0].done, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&process_waiters[1].done, __ATOMIC_ACQUIRE)) sched_yield();
    futex(&word, FUTEX_WAKE_PRIVATE, 2, 0, 0, 0);
    join(threads[0]); join(threads[1]);
    check((process_waiters[0].result == -EINTR && process_waiters[1].result == 0) ||
          (process_waiters[1].result == -EINTR && process_waiters[0].result == 0), "process signal selection FAIL");
    puts("multiple pipe readers ok");
    action.sa_flags = SA_RESTART;
    check(sigaction(SIGUSR1, &action, 0) == 0, "restart action FAIL");
    for (int kind = 0; kind < 3; kind += 2) {
        check(pipe(fds) == 0, "restart pipe FAIL");
        struct job job = {.kind = kind, .fd = fds[0]};
        start(&thread, &job);
        send(&job);
        usleep(20000);
        check(!__atomic_load_n(&job.done, __ATOMIC_ACQUIRE), "restart returned early FAIL");
        if (kind == 0) futex(&word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
        else check(write(fds[1], "x", 1) == 1, "restart write FAIL");
        join(thread);
        check(job.result == (kind == 0 ? 0 : 1), "restart result FAIL");
        close(fds[0]); close(fds[1]);
    }
    struct job timed_restart = {.kind = 6};
    struct timespec started, ended;
    check(clock_gettime(CLOCK_MONOTONIC, &started) == 0, "restart clock FAIL");
    start(&thread, &timed_restart);
    usleep(100000);
    send(&timed_restart);
    join(thread);
    check(clock_gettime(CLOCK_MONOTONIC, &ended) == 0, "restart clock end FAIL");
    long elapsed = (ended.tv_sec - started.tv_sec) * 1000000000L + ended.tv_nsec - started.tv_nsec;
    check(timed_restart.result == -ETIMEDOUT && elapsed >= 190000000 && elapsed < 290000000, "timed restart deadline FAIL");
    action.sa_flags = 0;
    check(sigaction(SIGUSR1, &action, 0) == 0, "race action FAIL");
    puts("SA_RESTART ok");
    struct timespec timeout = {0, 1000000};
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 1, 0, 0, 0) == -EAGAIN, "futex mismatch FAIL");
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAIT_PRIVATE, 0, (long)&timeout, 0, 0) == -ETIMEDOUT, "futex timeout FAIL");
    struct job bitset = {.kind = 4};
    start(&thread, &bitset);
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, 0, 1) == 0, "bitset mismatch FAIL");
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, 0, 2) == 1, "bitset wake FAIL");
    join(thread);
    check(bitset.result == 0, "bitset result FAIL");
    for (int i = 0; i < 24; ++i) {
        struct job job = {.kind = 0};
        start(&thread, &job);
        if (i & 1) {
            send(&job);
            futex(&word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
        } else {
            futex(&word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
            long sent = __syscall(SYS_tgkill, getpid(), job.tid, SIGUSR1, 0, 0, 0);
            check(sent == 0 || sent == -ESRCH, "race signal FAIL");
        }
        join(thread);
        check(job.result == 0 || job.result == -EINTR, "wake race FAIL");
    }
    struct timespec expired = {0, 1};
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAIT_BITSET_PRIVATE, 0, (long)&expired, 0, 1) == -ETIMEDOUT, "absolute futex FAIL");
    check(__syscall(SYS_futex, (long)&word, FUTEX_WAIT_BITSET_PRIVATE, 0, 0, 0, 0) == -EINVAL, "empty bitset FAIL");
    check(__syscall(SYS_futex, (long)&word + 1, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0) == -EINVAL, "futex alignment FAIL");
    check(__syscall(SYS_nanosleep, 1, 0, 0, 0, 0, 0) == -EFAULT, "sleep pointer FAIL");
    struct timespec invalid = {0, 1000000000};
    check(__syscall(SYS_nanosleep, (long)&invalid, 0, 0, 0, 0, 0) == -EINVAL, "sleep validation FAIL");
    check(__syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 1, (long)&expired, 1, 0, 0) == 0, "absolute sleep FAIL");
    puts("futex timeout bitsets races ok");
    alarm(1);
    struct timespec request = {5, 0}, remaining;
    check(nanosleep(&request, &remaining) == -1 && errno == EINTR && remaining.tv_sec >= 3, "alarm sleep FAIL");
    puts("alarm EINTR ok");
    return 0;
}
