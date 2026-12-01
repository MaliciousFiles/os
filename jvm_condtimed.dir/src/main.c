#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int flag;

static void add_ms(struct timespec *ts, long ms) {
    ts->tv_nsec += (ms % 1000) * 1000000L;
    ts->tv_sec += ms / 1000 + ts->tv_nsec / 1000000000L;
    ts->tv_nsec %= 1000000000L;
}

static long ms_since(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

static void *signaller(void *arg) {
    (void)arg;
    usleep(50000);
    pthread_mutex_lock(&lock);
    flag = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&lock);
    return 0;
}

int main(void) {
    struct timespec start;
    struct timespec until;
    if (clock_gettime(CLOCK_REALTIME, &start) != 0) {
        puts("clock_gettime FAIL");
        return 1;
    }
    puts("clock_gettime ok");
    until = start;
    add_ms(&until, 200);
    pthread_mutex_lock(&lock);
    int r = pthread_cond_timedwait(&cv, &lock, &until);
    pthread_mutex_unlock(&lock);
    puts(r == ETIMEDOUT ? "timed wait timed out" : "timed wait FAIL");
    puts(ms_since(*start) >= 190 ? "waited long enough" : "returned early FAIL");
    clock_gettime(CLOCK_REALTIME, &start);
    until = start;
    add_ms(&until, 3000);
    pthread_t th;
    if (pthread_create(&th, signaller, 0)) {
        puts("create FAIL");
        return 1;
    }
    pthread_mutex_lock(&lock);
    r = 0;
    while (!flag && r == 0) {
        r = pthread_cond_timedwait(&cv, &lock, &until);
    }
    pthread_mutex_unlock(&lock);
    puts(flag && r == 0 ? "woken by signal" : "signal wake FAIL");
    puts(ms_since(&start) < 2000 ? "woke early" : "woke late FAIL");
    pthread_join(th, 0);
    return 0;
}