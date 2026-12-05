#pragma once

#include <pthread.h>
#include <unistd.h>

// Signal numbers, Linux's values: 1 to 64
#define SIGHUP 1
#define SIGINT 2
#define SIGQUIT 3
#define SIGILL 4
#define SIGTRAP 5
#define SIGABRT 6
#define SIGBUS 7
#define SIGFPE 8
#define SIGKILL 9
#define SIGUSR1 10
#define SIGSEGV 11
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22
#define SIGURG 23
#define SIGWINCH 28
#define SIGSYS 31
// glibc keeps 32 and 33 for itself, real-time signals start at 34
#define SIGRTMIN 34
#define SIGRTMAX 64
#define NSIG 65

#define SIG_DFL ((void (*)(int))0)
#define SIG_IGN ((void (*)(int))1)
#define SIG_ERR ((void (*)(int))-1)

// sa_flags
#define SA_NOCLDSTOP 1
#define SA_NOCLDWAIT 2
#define SA_SIGINFO 4
#define SA_ONSTACK 0x08000000
#define SA_RESTART 0x10000000
#define SA_NODEFER 0x40000000
#define SA_RESETHAND ((int)0x80000000)

// sigprocmask's how
#define SIG_BLOCK 0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

// si_code: who sent a signal, or what kind of fault it is
#define SI_USER 0       // kill
#define SI_KERNEL 0x80  // the kernel (alarm, general protection fault)
#define SI_TKILL (-6)   // tgkill, pthread_kill
#define SEGV_MAPERR 1   // SIGSEGV: nothing mapped there
#define SEGV_ACCERR 2   // SIGSEGV: mapped, but not with that access
#define FPE_INTDIV 1    // SIGFPE: integer divide by zero
#define ILL_ILLOPN 2    // SIGILL: illegal operand

// uc_stack's ss_flags
#define SS_ONSTACK 1
#define SS_DISABLE 2
// sigaltstacks smallest stack, size enough for most handlers
#define MINSIGSTKSZ 2048
#define SIGSTKSZ 8192

typedef int sig_atomic_t;
typedef unsigned long sigset_t; // bit sig-1 for signal sig
typedef struct {
    int si_signo, si_errno, si_code;
    union {
        struct { pid_t si_pid; unsigned si_uid; };
        void *si_addr;
        char __padding[112];
    };
} siginfo_t;

typedef struct {
    void *ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_t;

struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t *, void *);
    };
    sigset_t sa_mask;
    int sa_flags;
    void (*sa_restorer)(void);
};

int sigaction(int sig, const struct sigaction *action, struct sigaction *old);
void (*signal(int sig, void (*handler)(int)))(int);
int kill(pid_t pid, int sig);
int raise(int sig);
int sigemptyset(sigset_t *set);
int sigfillset(sigset_t *set);
int sigaddset(sigset_t *set, int sig);
int sigdelset(sigset_t *set, int sig);
int sigismember(const sigset_t *set, int sig);

// sigprocmask: the calling thread's blocked signals, -1 and errno on error
// pthread_sigmask: the same, but returns the error number
// tgkill: sig to thread tid of process tgid only
// pthread_kill: tgkill to a pthread, returns the error number
int sigprocmask(int how, const sigset_t *set, sigset_t *old);
int pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
int tgkill(pid_t tgid, pid_t tid, int sig);
int pthread_kill(pthread_t thread, int sig);

// sigpending: the pending signals the calling thread blocks
// sigaltstack: the calling thread's stack for SA_ONSTACK handlers
int sigpending(sigset_t *set);
int sigaltstack(const stack_t *ss, stack_t *old);
