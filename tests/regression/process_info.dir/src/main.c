#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern long __syscall(long, long, long, long, long, long, long);
static void check(int condition, const char *name) {
    if (!condition) { puts(name); _exit(1); }
}
static long call(long n, long a, long b, long c, long d) {
    return __syscall(n, a, b, c, d, 0, 0);
}
struct uts { char system[65], node[65], release[65], version[65], machine[65], domain[65]; };
struct info {
    long uptime;
    unsigned long loads[3], total, free, shared, buffers, swap, swapfree;
    unsigned short procs, pad;
    unsigned long high, highfree;
    unsigned unit;
};
struct limit { unsigned long current, maximum; };
static int faults;
struct context { unsigned long flags, link, stack[3], regs[23]; };
static void fault_handler(int sig, siginfo_t *info, void *context) {
    struct context *uc = context;
    check(info->si_signo == sig && info->si_addr == (void*)uc->regs[16], "fault address FAIL");
    if (sig == 4) check(info->si_code == 2 && uc->regs[20] == 6, "ILL code FAIL");
    else check(sig == 8 && info->si_code == 1, "FPE code FAIL");
    uc->regs[16] += 2;
    ++faults;
}
static void stack_probe(void) {
    volatile char bytes[256 * 1024];
    for (unsigned i = 0; i < sizeof(bytes); i += 4096) bytes[i] = 7;
    check(bytes[0] == 7 && bytes[sizeof(bytes) - 4096] == 7, "large stack FAIL");
}
int main(void) {
    check(call(102, 0, 0, 0, 0) == 0 && call(107, 0, 0, 0, 0) == 0 &&
          call(104, 0, 0, 0, 0) == 0 && call(108, 0, 0, 0, 0) == 0, "ids FAIL");
    struct uts name;
    check(call(63, (long)&name, 0, 0, 0) == 0 && !memcmp(name.system, "Linux", 6) &&
          !memcmp(name.machine, "x86_64", 7), "uname FAIL");
    check(call(63, 1, 0, 0, 0) == -EFAULT, "uname EFAULT FAIL");
    struct info info;
    check(sizeof(info) == 112 && call(99, (long)&info, 0, 0, 0) == 0 && info.total &&
          info.free && info.free <= info.total && info.unit == 1 && info.procs, "sysinfo FAIL");
    unsigned long mask[4] = {0, 123, 123, 123};
    check(call(204, 0, sizeof(mask), (long)mask, 0) == 8 && mask[0] && mask[1] == 123, "affinity FAIL");
    check(call(204, 0, 1, (long)mask, 0) == -EINVAL, "affinity size FAIL");
    check(call(204, 2147483647, sizeof(mask), (long)mask, 0) == -ESRCH, "affinity ESRCH FAIL");
    check(call(204, 0, sizeof(mask), 1, 0) == -EFAULT, "affinity EFAULT FAIL");
    char threadname[16];
    check(call(157, 15, (long)"worker-abcdefghijklmnop", 0, 0) == 0 &&
          call(157, 16, (long)threadname, 0, 0) == 0 && !memcmp(threadname, "worker-abcdefgh", 16), "prctl name FAIL");
    check(call(157, 15, 1, 0, 0) == -EFAULT && call(157, 999, 0, 0, 0) == -EINVAL, "prctl errors FAIL");
    check(call(157, 3, 0, 0, 0) == 1 && call(157, 4, 0, 0, 0) == 0 &&
          call(157, 3, 0, 0, 0) == 0 && call(157, 4, 1, 0, 0) == 0, "dumpable FAIL");
    check(call(157, 38, 1, 0, 0) == 0 && call(157, 39, 0, 0, 0) == 1, "no_new_privs FAIL");
    puts("information ok");
    struct limit old, update = {4, 1024};
    check(call(302, 0, 7, 0, (long)&old) == 0 && old.current == 1024 && old.maximum == 1024, "nofile query FAIL");
    check(call(302, 0, 7, (long)&update, 0) == 0, "nofile set FAIL");
    int fd = open("/sbin/init", O_RDONLY);
    check(fd == 3 && open("/sbin/init", O_RDONLY) == -1 && errno == EMFILE, "nofile enforce FAIL");
    check(dup3(0, 4, 0) == -1 && errno == EBADF, "dup limit FAIL");
    int pipefd[2];
    check(pipe(pipefd) == -1 && errno == EMFILE, "pair limit FAIL");
    check(close(fd) == 0 && pipe(pipefd) == -1 && errno == EMFILE, "pair rollback FAIL");
    check(open("/sbin/init", O_RDONLY) == 3 && close(3) == 0, "pair no leak FAIL");
    check(call(302, 0, 7, (long)&old, 0) == 0, "nofile restore FAIL");
    update = (struct limit){5, 4};
    check(call(302, 0, 7, (long)&update, 0) == -EINVAL, "limit validation FAIL");
    update = (struct limit){1025, 1025};
    check(call(302, 0, 7, (long)&update, 0) == -EPERM, "limit ceiling FAIL");
    check(call(302, 0, 7, 1, 0) == -EFAULT && call(302, 2147483647, 7, 0, 0) == -ESRCH, "limit errors FAIL");
    check(call(302, 0, 3, 0, (long)&old) == 0 && old.current == 8 * 1024 * 1024 && old.maximum >= old.current, "stack query FAIL");
    stack_probe();
    pid_t stack_child = fork();
    check(stack_child >= 0, "stack fork FAIL");
    if (!stack_child) {
        update = (struct limit){65536, old.maximum};
        check(call(302, 0, 3, (long)&update, 0) == 0, "stack lower FAIL");
        unsigned long sp;
        asm volatile("mov %%rsp, %0" : "=r"(sp));
        *(volatile char*)(sp - 2 * 1024 * 1024) = 1;
        _exit(1);
    }
    int stack_status;
    check(waitpid(stack_child, &stack_status, 0) == stack_child && (stack_status & 127) == 11, "stack enforcement FAIL");
    stack_child = fork();
    check(stack_child >= 0, "stack growth fork FAIL");
    if (!stack_child) {
        update = (struct limit){16 * 1024 * 1024, old.maximum};
        check(call(302, 0, 3, (long)&update, 0) == 0, "stack raise FAIL");
        unsigned long sp;
        asm volatile("mov %%rsp, %0" : "=r"(sp));
        *(volatile char*)(sp - 12 * 1024 * 1024) = 1;
        _exit(0);
    }
    check(waitpid(stack_child, &stack_status, 0) == stack_child && stack_status == 0, "stack growth FAIL");
    check(call(302, 0, 3, 0, (long)&update) == 0 && update.current == old.current, "stack fork isolation FAIL");
    stack_child = fork();
    check(stack_child >= 0, "exec limit fork FAIL");
    if (!stack_child) {
        update = (struct limit){0, old.maximum};
        check(call(302, 0, 3, (long)&update, 0) == 0, "exec limit set FAIL");
        char *args[] = {"/sbin/init", 0};
        check(execve(args[0], args, 0) == -1 && errno == E2BIG, "exec limit error FAIL");
        _exit(0);
    }
    check(waitpid(stack_child, &stack_status, 0) == stack_child && stack_status == 0, "exec limit FAIL");
    puts("limits ok");
    struct sigaction action = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO};
    check(sigaction(4, &action, 0) == 0 && sigaction(8, &action, 0) == 0, "fault sigaction FAIL");
    asm volatile("ud2");
    asm volatile("xor %%edx, %%edx; mov $1, %%eax; xor %%ecx, %%ecx; div %%ecx" ::: "rax", "rcx", "rdx", "cc");
    check(faults == 2, "fault recovery FAIL");
    pid_t child = fork();
    check(child >= 0, "fork FAIL");
    if (!child) {
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(4, &action, 0);
        asm volatile("ud2");
        _exit(1);
    }
    int status;
    check(waitpid(child, &status, 0) == child && (status & 127) == 4, "default fault FAIL");
    puts("faults ok");
    return 0;
}
