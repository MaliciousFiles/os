#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <sys/futex.h>
#include <unistd.h>

long raw_clone(unsigned long flags, void *stack_top, int *ptid, int *ctid, void *tls, void (*fn)(void *), void *arg);
asm(".text\n"
    ".global raw_clone\n"
    "raw_clone:\n"
    "  mov %rcx, %r10\n"
    "  mov 8(%rsp), %rax\n"
    "  sub $16, %rsi\n"
    "  mov %r9, 8(%rsi)\n"
    "  mov %rax, 0(%rsi)\n"
    "  mov $56, %eax\n"
    "  syscall\n"
    "  test %rax, %rax\n"
    "  jnz 1f\n"
    "  pop %rdi\n"
    "  pop %rax\n"
    "  call *%rax\n"
    "  mov $60, %eax\n"
    "  xor %edi, %edi\n"
    "  syscall\n"
    "  ud2\n"
    "1: ret\n");
static volatile int child_ran;
static int tidv = -1;
static int clear_slot = 1;
static char child_stack[16384] __attribute__((aligned(16)));

static void child(void *arg) {
    child_ran = (int)(long)arg;
}

int main(void) {
    long r = syscall(SYS_set_tid_address, (long)&clear_slot, 0, 0, 0, 0, 0);
    puts(r == gettid() ? "set_tid_address returns tid" : "set_tid_address FAIL");
    syscall(SYS_set_tid_address, 0, 0, 0, 0, 0, 0);
    r = syscall(SYS_clone, CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | 17, (long)(child_stack + sizeof(child_stack)), 0, 0, 0, 0);
    puts(r == -1 && errno == EINVAL ? "exit signal rejected" : "exit signal FAIL");
    unsigned long flags = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    r = raw_clone(flags, child_stack + sizeof(child_stack), &tidv, &tidv, 0, child, (void *)1);
    if (r <= 0) {
        puts("clone FAIL");
        return 1;
    }
    puts("clone returned tid");
    int v;
    while ((v = __atomic_load_n(&tidv, __ATOMIC_ACQUIRE)) != 0) {
        futex((uint32_t *)&tidv, FUTEX_WAIT, v, 0, 0, 0);
    }
    puts(child_ran == 1 ? "child ran" : "child FAIL");
    puts("tid cleared and woken");
    return 0;
}