/* Integration regression: compile only during development; run with net_poll.test.
 * Exercise the shared readiness/lifetime ABI, named Unix streams and UDP batches.
 * The root pathname is intentionally new on each freshly booted ramdisk.
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#define FAILS(call, error) ((call) == -1 && errno == (error))
static void need(int ok, const char *label) {
  char line[160];
  size_t n = strlen(label);
  if (n > sizeof(line) - 6) n = sizeof(line) - 6;
  memcpy(line, ok ? "ok   " : "FAIL ", 5);
  memcpy(line + 5, label, n); line[5 + n] = 0;
  puts(line);
  if (!ok) _exit(1);
}
static int readable(int fd) {
  struct pollfd p = {fd, POLLIN, 0};
  return poll(&p, 1, 1000) == 1 && (p.revents & POLLIN);
}

static void readiness(void) {
  struct pollfd invalid[2] = {{-1, POLLIN, 99}, {999, POLLIN, 0}};
  need(poll(invalid, 2, 0) == 1 && invalid[0].revents == 0 && invalid[1].revents == POLLNVAL,
       "poll ignores negative fds and reports invalid fds");
  int e = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), ep = epoll_create1(EPOLL_CLOEXEC);
  need(e >= 0 && ep >= 0 && fcntl(e, F_GETFD) == FD_CLOEXEC && fcntl(ep, F_GETFD) == FD_CLOEXEC,
       "eventfd and epoll creation flags");
  struct epoll_event req = {.events = EPOLLIN | EPOLLET, .data.u64 = 0x12345678}, out[4];
  need(epoll_ctl(ep, EPOLL_CTL_ADD, e, &req) == 0 &&
       FAILS(epoll_ctl(ep, EPOLL_CTL_ADD, e, &req), EEXIST) &&
       FAILS(epoll_ctl(ep, EPOLL_CTL_MOD, 999, &req), EBADF) &&
       FAILS(epoll_wait(ep, out, 0, 0), EINVAL), "epoll validation");
  need(epoll_wait(ep, out, 4, 0) == 0, "empty epoll has no events");
  eventfd_t value = 1;
  need(eventfd_write(e, value) == 0 && epoll_wait(ep, out, 4, 1000) == 1 &&
       out[0].data.u64 == 0x12345678 && (out[0].events & EPOLLIN), "edge notification and user data");
  need(epoll_wait(ep, out, 4, 0) == 0, "edge notification is not repeated without a transition");
  need(eventfd_read(e, &value) == 0 && value == 1 && eventfd_write(e, 2) == 0 &&
       epoll_wait(ep, out, 4, 1000) == 1, "drain and refill produces a new edge");
  req.events = EPOLLIN | EPOLLONESHOT;
  need(epoll_ctl(ep, EPOLL_CTL_MOD, e, &req) == 0 && epoll_wait(ep, out, 4, 0) == 1 &&
       epoll_wait(ep, out, 4, 0) == 0 && epoll_ctl(ep, EPOLL_CTL_MOD, e, &req) == 0 &&
       epoll_wait(ep, out, 4, 0) == 1, "one-shot disables until MOD rearms");
  need(eventfd_read(e, &value) == 0 && value == 2, "eventfd accumulates its counter");
  value = UINT64_MAX - 1;
  need(eventfd_write(e, value) == 0 && FAILS(eventfd_write(e, 1), EAGAIN) &&
       FAILS(eventfd_write(e, UINT64_MAX), EINVAL), "eventfd overflow is bounded");
  struct pollfd p = {e, POLLIN | POLLOUT, 0};
  need(poll(&p, 1, 0) == 1 && (p.revents & POLLIN) && !(p.revents & POLLOUT) &&
       eventfd_read(e, &value) == 0 && value == UINT64_MAX - 1, "full eventfd readiness and drain");
  need(epoll_ctl(ep, EPOLL_CTL_DEL, e, NULL) == 0 &&
       FAILS(epoll_ctl(ep, EPOLL_CTL_DEL, e, NULL), ENOENT), "epoll DEL accepts NULL and validates membership");
  close(e);
  e = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
  need(e >= 0 && eventfd_read(e, &value) == 0 && value == 1 &&
       eventfd_read(e, &value) == 0 && value == 1 && FAILS(eventfd_read(e, &value), EAGAIN),
       "eventfd semaphore reads one at a time");
  close(e);
  struct timespec zero = {0};
  sigset_t mask;
  sigemptyset(&mask);
  need(epoll_pwait2(ep, out, 4, &zero, &mask) == 0, "epoll_pwait2 timespec and temporary signal mask");

  int pipes[2];
  need(pipe2(pipes, O_NONBLOCK | O_CLOEXEC) == 0, "pipe2 flags");
  req.events = EPOLLIN;
  need(epoll_ctl(ep, EPOLL_CTL_ADD, pipes[1], &req) == 0 && close(pipes[1]) == 0,
       "epoll registration does not hold a pipe endpoint open");
  char c;
  need(read(pipes[0], &c, 1) == 0, "last writer close delivers pipe EOF");
  close(pipes[0]);
  close(ep);
}

static void timers(void) {
  int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  struct itimerspec value = {.it_value = {0, 1000000}}, old;
  need(timer >= 0 && timerfd_settime(timer, 0, &value, &old) == 0 &&
       old.it_value.tv_sec == 0 && old.it_value.tv_nsec == 0, "timerfd arms a relative timer");
  uint64_t count = 0;
  need(readable(timer) && read(timer, &count, sizeof(count)) == 8 && count == 1,
       "timerfd poll wakeup and expiration count");
  need(FAILS(read(timer, &count, sizeof(count)), EAGAIN) && timerfd_gettime(timer, &old) == 0 &&
       old.it_value.tv_sec == 0 && old.it_value.tv_nsec == 0, "one-shot timerfd drains and disarms");
  value.it_interval.tv_nsec = 1000000;
  need(timerfd_settime(timer, 0, &value, NULL) == 0 && readable(timer) &&
       read(timer, &count, sizeof(count)) == 8 && count >= 1, "periodic timerfd fires");
  memset(&value, 0, sizeof(value));
  need(timerfd_settime(timer, 0, &value, NULL) == 0 &&
       FAILS(read(timer, &count, sizeof(count)), EAGAIN), "timerfd can be cancelled");
  close(timer);
}

static void named_unix(int abstract) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  const char *path = abstract ? "net_poll_abstract" : "/net_poll.sock";
  size_t n = strlen(path);
  memcpy(addr.sun_path + (abstract ? 1 : 0), path, n + 1);
  socklen_t len = offsetof(struct sockaddr_un, sun_path) + n + 1;
  int l = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
  need(l >= 0 && c >= 0 && bind(l, (struct sockaddr *)&addr, len) == 0 && listen(l, 4) == 0,
       abstract ? "abstract Unix listener" : "pathname Unix listener");
  need(connect(c, (struct sockaddr *)&addr, len) == 0 && readable(l), "named Unix connect and listener readiness");
  int s = accept4(l, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
  need(s >= 0 && close(l) == 0 && send(c, "unix", 4, MSG_NOSIGNAL) == 4 && readable(s),
       "accepted Unix child survives listener close");
  char buf[8];
  need(recv(s, buf, sizeof(buf), 0) == 4 && !memcmp(buf, "unix", 4) && shutdown(c, SHUT_WR) == 0 &&
       readable(s) && recv(s, buf, sizeof(buf), 0) == 0, "named Unix stream data and half-close");
  struct sockaddr_un local;
  socklen_t local_len = sizeof(local);
  need(getsockname(s, (struct sockaddr *)&local, &local_len) == 0 && local_len == len &&
       !memcmp(&local, &addr, len), "accepted Unix local name preserved");
  close(c); close(s);
}

static void batches(void) {
  int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
  socklen_t len = sizeof(addr);
  need(r >= 0 && s >= 0 && bind(r, (struct sockaddr *)&addr, len) == 0 &&
       getsockname(r, (struct sockaddr *)&addr, &len) == 0, "UDP batch receiver");
  char payload[2][4] = {"abc", "xyz"}, buffers[2][8] = {{0}};
  struct iovec sending[2][2], receiving[2];
  struct mmsghdr out[2] = {0}, in[2] = {0};
  for (int i = 0; i < 2; ++i) {
    sending[i][0] = (struct iovec){payload[i], 1};
    sending[i][1] = (struct iovec){payload[i] + 1, 2};
    out[i].msg_hdr.msg_name = &addr; out[i].msg_hdr.msg_namelen = len;
    out[i].msg_hdr.msg_iov = sending[i]; out[i].msg_hdr.msg_iovlen = 2;
    receiving[i] = (struct iovec){buffers[i], sizeof(buffers[i])};
    in[i].msg_hdr.msg_iov = &receiving[i]; in[i].msg_hdr.msg_iovlen = 1;
  }
  need(sendmmsg(s, out, 2, MSG_NOSIGNAL) == 2 && out[0].msg_len == 3 && out[1].msg_len == 3,
       "sendmmsg gathers iovecs and preserves datagrams");
  struct timespec timeout = {1, 0};
  need(recvmmsg(r, in, 2, 0, &timeout) == 2 && in[0].msg_len == 3 && in[1].msg_len == 3 &&
       !memcmp(buffers[0], "abc", 3) && !memcmp(buffers[1], "xyz", 3), "recvmmsg receives ordered datagrams");
  timeout = (struct timespec){0, 1000000};
  need(recvmmsg(r, in, 2, 0, &timeout) == 0, "recvmmsg timeout returns an empty batch");
  close(r); close(s);
}

int main(void) {
  readiness(); timers(); named_unix(1); named_unix(0); batches();
  puts("done");
  return 0;
}
