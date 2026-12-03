#include <errno.h>
#include <fcntl.h>
#include <graphics.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);

static void check(int ok, const char *label) {
    if (!ok) { puts(label); _exit(1); }
}
static void handler(int sig) { (void)sig; }

enum { READ, WRITE, ACCEPT, POLL, EPOLL, RECV_ALL };
struct job {
    int fd, operation, tid, ready;
    long result;
};
static void *worker(void *argument) {
    struct job *job = argument;
    uint64_t value = 1;
    job->tid = gettid();
    __atomic_store_n(&job->ready, 1, __ATOMIC_RELEASE);
    switch (job->operation) {
    case READ:
        job->result = __syscall(SYS_read, job->fd, (long)&value, 8, 0, 0, 0);
        break;
    case WRITE:
        job->result = __syscall(SYS_write, job->fd, (long)&value, 8, 0, 0, 0);
        break;
    case ACCEPT:
        job->result = __syscall(SYS_accept, job->fd, 0, 0, 0, 0, 0);
        break;
    case POLL: {
        struct pollfd p = {job->fd, POLLIN, 0};
        job->result = __syscall(SYS_poll, (long)&p, 1, -1, 0, 0, 0);
        break;
    }
    case EPOLL: {
        struct epoll_event event;
        job->result = __syscall(SYS_epoll_wait, job->fd, (long)&event, 1, -1, 0, 0);
        break;
    }
    case RECV_ALL:
        job->result = __syscall(SYS_recvfrom, job->fd, (long)&value, 8, MSG_WAITALL, 0, 0);
        break;
    }
    return 0;
}

static void interrupt_wait(int fd, int operation, long expected, const char *label) {
    struct job job = {.fd = fd, .operation = operation};
    pthread_t thread;
    check(pthread_create(&thread, worker, &job) == 0, "create FAIL");
    while (!__atomic_load_n(&job.ready, __ATOMIC_ACQUIRE)) sched_yield();
    usleep(30000);
    check(__syscall(SYS_tgkill, getpid(), job.tid, SIGUSR1, 0, 0, 0) == 0, "signal FAIL");
    check(pthread_join(thread, 0) == 0, "join FAIL");
    check(job.result == expected, label);
}

int main(void) {
    struct graphics_surface surface;
    check(graphics_surface_init(&surface, 0) == 0 && surface.display.width > 0 &&
          surface.display.height > 0, "framebuffer init FAIL");
    graphics_surface_clear(&surface, 0x204060);
    check(graphics_surface_present(&surface) == 0, "framebuffer present FAIL");
    graphics_surface_destroy(&surface);
    puts("framebuffer available and presentation ok");
    struct sigaction action = {.sa_handler = handler};
    check(sigaction(SIGUSR1, &action, 0) == 0, "sigaction FAIL");

    int event = eventfd(0, 0);
    check(event >= 0, "eventfd FAIL");
    interrupt_wait(event, READ, -EINTR, "eventfd read EINTR FAIL");
    check(eventfd_write(event, UINT64_MAX - 1) == 0, "fill eventfd FAIL");
    interrupt_wait(event, WRITE, -EINTR, "eventfd write EINTR FAIL");
    eventfd_t value;
    check(eventfd_read(event, &value) == 0 && value == UINT64_MAX - 1, "eventfd unchanged FAIL");
    interrupt_wait(event, POLL, -EINTR, "poll EINTR FAIL");
    int ep = epoll_create1(0);
    struct epoll_event watch = {.events = EPOLLIN, .data.fd = event};
    check(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, event, &watch) == 0, "epoll setup FAIL");
    interrupt_wait(ep, EPOLL, -EINTR, "epoll EINTR FAIL");
    check(eventfd_write(event, 1) == 0 && epoll_wait(ep, &watch, 1, 1000) == 1,
          "epoll readiness after EINTR FAIL");
    close(ep); close(event);
    puts("eventfd poll epoll EINTR ok");

    int timer = timerfd_create(CLOCK_MONOTONIC, 0);
    check(timer >= 0, "timerfd FAIL");
    interrupt_wait(timer, READ, -EINTR, "timerfd EINTR FAIL");
    struct itimerspec when = {.it_value = {0, 1000000}};
    check(timerfd_settime(timer, 0, &when, 0) == 0 && read(timer, &value, 8) == 8 && value == 1,
          "timer callback after EINTR FAIL");
    close(timer);
    puts("timerfd EINTR and callback ok");

    int pair[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "socketpair FAIL");
    interrupt_wait(pair[0], READ, -EINTR, "unix read EINTR FAIL");
    check(write(pair[1], "x", 1) == 1 && read(pair[0], &value, 8) == 1, "unix after EINTR FAIL");
    check(fcntl(pair[0], F_SETFL, O_NONBLOCK) == 0, "unix nonblock FAIL");
    char bytes[4096] = {0};
    while (write(pair[0], bytes, sizeof(bytes)) > 0) {}
    check(errno == EAGAIN && fcntl(pair[0], F_SETFL, 0) == 0, "unix fill FAIL");
    interrupt_wait(pair[0], WRITE, -EINTR, "unix write EINTR FAIL");
    close(pair[0]); close(pair[1]);

    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "\0integration-waits"};
    check(listener >= 0 && bind(listener, (void *)&address, sizeof(address)) == 0 &&
          listen(listener, 1) == 0, "unix listener FAIL");
    interrupt_wait(listener, ACCEPT, -EINTR, "unix accept EINTR FAIL");
    close(listener);
    puts("unix socket read write accept EINTR ok");

    listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in inet = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(inet);
    check(listener >= 0 && bind(listener, (void *)&inet, size) == 0 && listen(listener, 4) == 0 &&
          getsockname(listener, (void *)&inet, &size) == 0, "tcp listener FAIL");
    interrupt_wait(listener, ACCEPT, -EINTR, "tcp accept EINTR FAIL");
    int client = socket(AF_INET, SOCK_STREAM, 0);
    check(client >= 0 && connect(client, (void *)&inet, size) == 0, "tcp connect FAIL");
    int server = accept(listener, 0, 0);
    check(server >= 0, "tcp accept FAIL");
    interrupt_wait(server, READ, -EINTR, "tcp read EINTR FAIL");
    check(write(client, "abc", 3) == 3, "tcp partial seed FAIL");
    interrupt_wait(server, RECV_ALL, 3, "tcp partial read lost on EINTR FAIL");
    close(server); close(client); close(listener);
    puts("tcp accept read EINTR and partial result ok");

    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    check(udp >= 0, "udp FAIL");
    interrupt_wait(udp, READ, -EINTR, "udp read EINTR FAIL");
    close(udp);
    int input = open("/dev/input0", O_RDONLY);
    check(input >= 0, "input open FAIL");
    interrupt_wait(input, READ, -EINTR, "input read EINTR FAIL");
    interrupt_wait(input, POLL, -EINTR, "input poll EINTR FAIL");
    int copy = dup3(input, 63, 0);
    check(copy >= 0 && fcntl(copy, F_SETFL, O_NONBLOCK) == 0 &&
          read(input, &value, 8) == -1 && errno == EAGAIN, "input shared nonblock FAIL");
    close(copy); close(input);
    puts("udp input EINTR and shared flags ok");
    return 0;
}
