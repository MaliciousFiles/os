/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

// System call numbers, Linux x86-64's (kernel/syscall.h)

#define SYS_read 0
#define SYS_poll 7
#define SYS_sendmsg 46
#define SYS_recvmsg 47
#define SYS_epoll_wait 232
#define SYS_epoll_ctl 233
#define SYS_epoll_pwait 281
#define SYS_timerfd_create 283
#define SYS_timerfd_settime 286
#define SYS_timerfd_gettime 287
#define SYS_eventfd2 290
#define SYS_epoll_create1 291
#define SYS_recvmmsg 299
#define SYS_sendmmsg 307
#define SYS_epoll_pwait2 441
#define SYS_write 1
#define SYS_open 2
#define SYS_close 3
#define SYS_lseek 8
#define SYS_mmap 9
#define SYS_brk 12
#define SYS_mincore 27
#define SYS_madvise 28
#define SYS_munmap 11
#define SYS_rt_sigaction 13
#define SYS_rt_sigprocmask 14
#define SYS_rt_sigreturn 15
#define SYS_ioctl 16
#define SYS_dup 32
#define SYS_dup2 33
#define SYS_sched_yield 24
#define SYS_nanosleep 35
#define SYS_alarm 37
#define SYS_getpid 39
#define SYS_clone 56
#define SYS_socket 41
#define SYS_connect 42
#define SYS_accept 43
#define SYS_sendto 44
#define SYS_recvfrom 45
#define SYS_shutdown 48
#define SYS_bind 49
#define SYS_listen 50
#define SYS_getsockname 51
#define SYS_getpeername 52
#define SYS_socketpair 53
#define SYS_setsockopt 54
#define SYS_getsockopt 55
#define SYS_fork 57
#define SYS_execve 59
#define SYS_exit 60        // ends the calling thread
#define SYS_wait4 61
#define SYS_fcntl 72
#define SYS_kill 62
#define SYS_getcwd 79
#define SYS_chdir 80
#define SYS_gettimeofday 96
#define SYS_exit_group 231 // ends the process, every thread
#define SYS_getppid 110
#define SYS_rt_sigpending 127
#define SYS_sigaltstack 131
#define SYS_arch_prctl 158
#define SYS_reboot 169
#define SYS_gettid 186
#define SYS_tkill 200
#define SYS_futex 202
#define SYS_set_tid_address 218
#define SYS_clock_gettime 228
#define SYS_tgkill 234
#define SYS_openat 257
#define SYS_dup3 292
#define SYS_pipe2 293
#define SYS_accept4 288
#define SYS_execveat 322
#define SYS_clone3 435
#define SYS_graphics_fill 1000
#define SYS_graphics_get_info 1001
#define SYS_graphics_present 1002
#define SYS_graphics_present_rect 1003
#define SYS_mprotect 10

#define SYS_uname 63
#define SYS_sysinfo 99
#define SYS_getuid 102
#define SYS_getgid 104
#define SYS_geteuid 107
#define SYS_getegid 108
#define SYS_prctl 157
#define SYS_sched_getaffinity 204
#define SYS_clock_getres 229
#define SYS_clock_nanosleep 230
#define SYS_prlimit64 302
