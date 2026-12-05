#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter;
static int ready;

static void say(const char *label, long v) {
    char buf[64];
    char tmp[24];
    int n = 0;
    int t = 0;
    while (*label) {
        buf[n++] = *label++;
    }
    unsigned long u = v < 0 ? -(unsigned long)v : (unsigned long)v;
    if (v < 0) {
        buf[n++] = '-';
    }
    do {
        tmp[t++] = '0' + (u % 10);
        u /= 10;
    } while (u);
    while (t) {
        buf[n++] = tmp[--t];
    }
    buf[n] = 0;
    puts(buf);
}

static void *work(void *arg) {
    (void)arg;
    for (int i = 0; i < 1000; i++) {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
    }
    return (void *)1;
}

static void *waiter(void *arg) {
    (void)arg;
    pthread_mutex_lock(&lock);
    while (!ready) {
        pthread_cond_wait(&cv, &lock);
    }
    pthread_mutex_unlock(&lock);
    return (void *)1;
}

int main(void) {
    pthread_t t[4];
    for (int i = 0; i < 4; i++) {
        if (pthread_create(&t[i], work, 0)) {
            puts("create FAIL");
            return 1;
        }
    }
    long joined = 0;
    for (int i = 0; i < 4; i++) {
        void *r = 0;
        pthread_join(t[i], &r);
        joined += (long)r;
    }
    say("joined=", joined);
    say("counter=", counter);
    pthread_t w;
    if (pthread_create(&w, waiter, 0)) {
        puts("create FAIL");
        return 1;
    }
    usleep(50000);
    pthread_mutex_lock(&lock);
    ready = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&lock);
    void *r = 0;
    pthread_join(w, &r);
    puts(r == (void *)1 ? "cond ok" : "cond FAIL");
    return 0;
}