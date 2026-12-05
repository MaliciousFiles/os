#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/syscall.h>
#include <unistd.h>

int poll(struct pollfd *fds, nfds_t count, int timeout) {
  return syscall(SYS_poll, (long)fds, count, timeout, 0, 0, 0);
}
int epoll_create1(int flags) { return syscall(SYS_epoll_create1, flags, 0, 0, 0, 0, 0); }
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
  return syscall(SYS_epoll_ctl, epfd, op, fd, (long)event, 0, 0);
}
int epoll_wait(int epfd, struct epoll_event *events, int count, int timeout) {
  return syscall(SYS_epoll_wait, epfd, (long)events, count, timeout, 0, 0);
}
int epoll_pwait(int epfd, struct epoll_event *events, int count, int timeout, const sigset_t *mask) {
  return syscall(SYS_epoll_pwait, epfd, (long)events, count, timeout, (long)mask, 8);
}
int epoll_pwait2(int epfd, struct epoll_event *events, int count, const struct timespec *timeout, const sigset_t *mask) {
  return syscall(SYS_epoll_pwait2, epfd, (long)events, count, (long)timeout, (long)mask, 8);
}
int eventfd(unsigned initial, int flags) { return syscall(SYS_eventfd2, initial, flags, 0, 0, 0, 0); }
int eventfd_read(int fd, eventfd_t *value) { return read(fd, value, 8) == 8 ? 0 : -1; }
int eventfd_write(int fd, eventfd_t value) { return write(fd, &value, 8) == 8 ? 0 : -1; }
int timerfd_create(int clock, int flags) { return syscall(SYS_timerfd_create, clock, flags, 0, 0, 0, 0); }
int timerfd_settime(int fd, int flags, const struct itimerspec *value, struct itimerspec *old) {
  return syscall(SYS_timerfd_settime, fd, flags, (long)value, (long)old, 0, 0);
}
int timerfd_gettime(int fd, struct itimerspec *value) {
  return syscall(SYS_timerfd_gettime, fd, (long)value, 0, 0, 0, 0);
}
