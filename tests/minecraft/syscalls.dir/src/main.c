#include "../../probe.h"
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/wait.h>

static unsigned char alt[16384];
static volatile int delivered, alt_ok, context_ok;
static void handler(int sig, siginfo_t *info, void *context) {
    char local;
    ucontext_t *u = context;
    delivered = sig == SIGUSR2 && info->si_signo == sig;
    alt_ok = (uintptr_t)&local >= (uintptr_t)alt && (uintptr_t)&local < (uintptr_t)(alt + sizeof(alt));
    context_ok = u->uc_stack.ss_sp == alt && u->uc_stack.ss_size == sizeof(alt) && u->uc_mcontext.gregs[REG_RIP];
}
static void *worker(void *p) { return p; }
static int fault_kind;
static void fault_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    int trap = fault_kind == 0 ? 6 : fault_kind == 1 ? 0 : 14;
    int expected = fault_kind == 0 ? SIGILL : fault_kind == 1 ? SIGFPE : SIGSEGV;
    int valid = sig == expected && info->si_signo == expected &&
        u->uc_mcontext.gregs[REG_TRAPNO] == trap && u->uc_mcontext.gregs[REG_RIP];
    if (fault_kind == 2) valid &= info->si_addr == (void *)0x1000 && u->uc_mcontext.gregs[REG_CR2] == 0x1000;
    _exit(valid ? 0 : 3);
}
static int fault_test(int kind) {
    int child = fork(), status = -1;
    if (!child) {
        fault_kind = kind;
        struct sigaction a = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO};
        sigaction(kind == 0 ? SIGILL : kind == 1 ? SIGFPE : SIGSEGV, &a, 0);
        if (kind == 0) asm volatile("ud2");
        if (kind == 1) asm volatile("xor %%edx,%%edx; mov $1,%%eax; xor %%ecx,%%ecx; div %%ecx" ::: "rax", "rcx", "rdx");
        if (kind == 2) { asm volatile("movb $1,(%0)" :: "r"(0x1000UL) : "memory"); }
        _exit(42);
    }
    return child > 0 && wait4(child, &status, 0, 0) == child && status == 0;
}
static void simple_handler(int sig) { (void)sig; }
struct restart_job { int tid, fd; };
static void *interrupt_and_write(void *p) {
    struct restart_job *j = p;
    usleep(20000);
    tgkill(getpid(), j->tid, SIGUSR1);
    usleep(20000);
    write(j->fd, "x", 1);
    return 0;
}
static int restart_test(void) {
    int fds[2];
    if (pipe2(fds, 0)) return 0;
    struct sigaction a = {.sa_handler = simple_handler, .sa_flags = SA_RESTART};
    sigaction(SIGUSR1, &a, 0);
    struct restart_job j = {gettid(), fds[1]};
    pthread_t thread;
    int created = pthread_create(&thread, interrupt_and_write, &j);
    char c = 0;
    long r = created ? -1 : RAW(0, fds[0], &c, 1, 0, 0, 0);
    if (!created) pthread_join(thread, 0);
    close(fds[0]); close(fds[1]);
    return r == 1 && c == 'x';
}
int main(void) {
    unsigned long fs = 0;
    RESULT("sys_arch_get_fs", RAW(158, 0x1003, &fs, 0, 0, 0, 0), 0);
    CHECK("sys_tls_base", fs != 0);
    RESULT("sys_arch_set_fs", RAW(158, 0x1002, fs, 0, 0, 0, 0), 0);
    RESULT("sys_set_tid_address", RAW(218, 0, 0, 0, 0, 0, 0), gettid());
    RESULT("sys_rseq_fallback", RAW(334, 0, 0, 0, 0, 0, 0), -38);
    RESULT("sys_robust_list", RAW(273, 0, 24, 0, 0, 0, 0), 0);
    unsigned char buffer[512] = {0};
    RESULT("sys_getrandom", RAW(318, buffer, 32, 0, 0, 0, 0), 32);
    RESULT("sys_uname", RAW(63, buffer, 0, 0, 0, 0, 0), 0);
    RESULT("sys_sysinfo", RAW(99, buffer, 0, 0, 0, 0, 0), 0);
    RESULT("sys_uid", RAW(102, 0, 0, 0, 0, 0, 0), 0);
    RESULT("sys_euid", RAW(107, 0, 0, 0, 0, 0, 0), 0);
    RESULT("sys_gid", RAW(104, 0, 0, 0, 0, 0, 0), 0);
    RESULT("sys_egid", RAW(108, 0, 0, 0, 0, 0, 0), 0);
    const char *clocks[] = {"sys_clock_0", "sys_clock_1", "sys_clock_2", "sys_clock_3"};
    for (int id = 0; id <= 3; ++id) {
        struct timespec t = {0};
        long r = RAW(228, id, &t, 0, 0, 0, 0);
        CHECK(clocks[id], !r && t.tv_nsec >= 0 && t.tv_nsec < 1000000000);
        if (r) detail(clocks[id], r, 0);
    }
    struct timespec resolution, zero = {0};
    RESULT("sys_clock_getres", RAW(229, 1, &resolution, 0, 0, 0, 0), 0);
    RESULT("sys_clock_nanosleep", RAW(230, 1, 0, &zero, 0, 0, 0), 0);
    RESULT("sys_gettimeofday", RAW(96, buffer, 0, 0, 0, 0, 0), 0);
    CHECK("sys_affinity", RAW(204, 0, sizeof(buffer), buffer, 0, 0, 0) > 0);
    RESULT("sys_sched_setaffinity", RAW(203, 0, 8, buffer, 0, 0, 0), 0);
    int parameter = 0;
    RESULT("sys_sched_getparam", RAW(143, 0, &parameter, 0, 0, 0, 0), 0);
    RESULT("sys_sched_setscheduler", RAW(144, 0, 0, &parameter, 0, 0, 0), 0);
    unsigned long limits[2] = {0};
    RESULT("sys_stack_rlimit", RAW(302, 0, 3, 0, limits, 0, 0), 0);
    CHECK("sys_stack_size", limits[0] >= 8UL * 1024 * 1024);
    RESULT("sys_nofile_rlimit", RAW(302, 0, 7, 0, limits, 0, 0), 0);
    RESULT("sys_getrlimit", RAW(97, 7, limits, 0, 0, 0, 0), 0);
    RESULT("sys_setrlimit", RAW(160, 7, limits, 0, 0, 0, 0), 0);
    CHECK("sys_umask", RAW(95, 022, 0, 0, 0, 0, 0) >= 0);
    RESULT("sys_getrusage", RAW(98, 0, buffer, 0, 0, 0, 0), 0);
    CHECK("sys_times", RAW(100, buffer, 0, 0, 0, 0, 0) >= 0);
    RESULT("sys_prctl_name", RAW(157, 15, "mc-probe", 0, 0, 0, 0), 0);
    unsigned int word = 0, other = 0;
    RESULT("sys_futex_timeout", RAW(202, &word, 128, 0, &zero, 0, 0), -110);
    RESULT("sys_futex_bitset_timeout", RAW(202, &word, 128 | 9, 0, &zero, 0, -1), -110);
    RESULT("sys_futex_requeue", RAW(202, &word, 128 | 3, 0, 0, &other, 0), 0);
    RESULT("sys_futex_cmp_requeue", RAW(202, &word, 128 | 4, 0, 0, &other, 0), 0);
    RESULT("sys_futex_wake_op", RAW(202, &word, 128 | 5, 0, 0, &other, 0), 0);
    stack_t stack = {.ss_sp = alt, .ss_size = sizeof(alt)};
    CHECK("sys_sigaltstack", sigaltstack(&stack, 0) == 0);
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_ONSTACK | SA_SIGINFO};
    CHECK("sys_sigaction", sigaction(SIGUSR2, &action, 0) == 0);
    sigset_t mask = 1UL << (SIGUSR2 - 1), pending = 0;
    CHECK("sys_signal_mask", sigprocmask(SIG_BLOCK, &mask, 0) == 0);
    CHECK("sys_tgkill", tgkill(getpid(), gettid(), SIGUSR2) == 0);
    CHECK("sys_sigpending", sigpending(&pending) == 0 && (pending & mask) && !delivered);
    CHECK("sys_signal_unmask", sigprocmask(SIG_UNBLOCK, &mask, 0) == 0 && delivered);
    CHECK("sys_signal_altstack_delivery", alt_ok);
    CHECK("sys_signal_ucontext_stack", context_ok);
    sigprocmask(SIG_BLOCK, &mask, 0);
    tgkill(getpid(), gettid(), SIGUSR2);
    sigset_t temporary_mask = 0;
    RESULT("sys_rt_sigsuspend", RAW(130, &temporary_mask, 8, 0, 0, 0, 0), -4);
    sigprocmask(SIG_UNBLOCK, &mask, 0);
    pthread_t thread;
    void *result = 0;
    int created = pthread_create(&thread, worker, (void *)42);
    CHECK("sys_clone3_tls_cleartid_join", !created && !pthread_join(thread, &result) && result == (void *)42);
    CHECK("sys_sigill_trap_context", fault_test(0));
    CHECK("sys_sigfpe_trap_context", fault_test(1));
    CHECK("sys_sigsegv_trap_context", fault_test(2));
    CHECK("sys_sa_restart_pipe", restart_test());
    int fd = eventfd(0, 0);
    if (fd >= 0) {
        long copy = RAW(72, fd, 0, 32, 0, 0, 0);
        CHECK("sys_fcntl_dupfd", copy >= 32);
        if (copy >= 0) close(copy);
        CHECK("sys_dup", (copy = RAW(32, fd, 0, 0, 0, 0, 0)) >= 0);
        if (copy >= 0) close(copy);
        RESULT("sys_dup2_self", RAW(33, fd, fd, 0, 0, 0, 0), fd);
        RESULT("sys_dup3_self_einval", RAW(292, fd, fd, 0, 0, 0, 0), -22);
        close(fd);
    }
    DEFER("sys_nodefer_resethand_suspend_legacy_clone_and_real_glibc_thread_stress");
    return finish();
}
