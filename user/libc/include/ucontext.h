#pragma once

#include <signal.h>


// indices into gregs
#define REG_R8 0
#define REG_R9 1
#define REG_R10 2
#define REG_R11 3
#define REG_R12 4
#define REG_R13 5
#define REG_R14 6
#define REG_R15 7
#define REG_RDI 8
#define REG_RSI 9
#define REG_RBP 10
#define REG_RBX 11
#define REG_RDX 12
#define REG_RAX 13
#define REG_RCX 14
#define REG_RSP 15
#define REG_RIP 16
#define REG_EFL 17
#define REG_CSGSFS 18
#define REG_ERR 19    // the fault error code
#define REG_TRAPNO 20 // the exception vector
#define REG_OLDMASK 21
#define REG_CR2 22    // the fault address
#define NGREG 23

typedef long long greg_t;
typedef greg_t gregset_t[NGREG];
// fxsave image
struct _libc_fpstate {
    unsigned short cwd, swd, ftw, fop;
    unsigned long rip, rdp;
    unsigned mxcsr, mxcr_mask;
    unsigned st[8][4];    // x87 registers
    unsigned xmm[16][4];  // XMM0 to XMM15
    unsigned reserved[24];
};
typedef struct _libc_fpstate *fpregset_t;

// mcontext: the machine context
// gregs: the general registers
// fpregs: the floating point registers
typedef struct {
    gregset_t gregs;
    fpregset_t fpregs; // NULL: rt_sigreturn restores the x87/SSE state from when the signal arrived
    unsigned long long __reserved1[8];
} mcontext_t;

// ucontext: the user context
// to match the kernels frame
typedef struct ucontext_t {
    unsigned long uc_flags;
    struct ucontext_t *uc_link;
    stack_t uc_stack;
    mcontext_t uc_mcontext;
    sigset_t uc_sigmask;
    unsigned long __sigmask_padding[15]; // glibc's sigset_t is 128 bytes
} ucontext_t;

// assert the size of the fxsave image
// assert the offset of the machine context
// assert the offset of the signal mask
_Static_assert(sizeof(struct _libc_fpstate) == 512, "fxsave's image is 512 bytes");
_Static_assert(__builtin_offsetof(ucontext_t, uc_mcontext) == 40, "matches the kernel's frame");
_Static_assert(__builtin_offsetof(ucontext_t, uc_sigmask) == 296, "matches the kernel's frame");
