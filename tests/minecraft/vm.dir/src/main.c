#include "../../probe.h"
#include <sys/mman.h>
#include <sys/wait.h>

int main(void) {
    size_t length = 256UL * 1024 * 1024;
    char *p = mmap(0, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK("vm_heap_reserve_256m", p != MAP_FAILED);
    if (p != MAP_FAILED) {
        CHECK("vm_commit_middle", mprotect(p + 4096, 4096, PROT_READ | PROT_WRITE) == 0);
        p[4096] = 42;
        CHECK("vm_commit_zero_and_write", p[4096] == 42 && p[4097] == 0);
        int child = fork(), status = -1;
        if (!child) { *(volatile char *)p = 1; _exit(42); }
        CHECK("vm_guard_fault", child > 0 && wait4(child, &status, 0, 0) == child && WTERMSIG(status) == 11);
        CHECK("vm_decommit", mprotect(p + 4096, 4096, PROT_NONE) == 0);
        CHECK("vm_recommit", mprotect(p + 4096, 4096, PROT_READ | PROT_WRITE) == 0 && p[4096] == 42);
        CHECK("vm_dontneed_zero", madvise(p + 4096, 4096, MADV_DONTNEED) == 0 && p[4096] == 0);
        CHECK("vm_unmap_reservation", munmap(p, length) == 0);
    }
    unsigned char *code = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int jit = 0;
    if (code != MAP_FAILED) {
        /* mov eax,42; ret -- a minimal JIT code-cache publication. */
        code[0] = 0xb8; code[1] = 42; code[2] = code[3] = code[4] = 0; code[5] = 0xc3;
        if (!mprotect(code, 4096, PROT_READ | PROT_EXEC)) jit = ((int (*)(void))code)() == 42;
        munmap(code, 4096);
    }
    CHECK("vm_jit_rw_to_rx", jit);
    const unsigned long flags[] = {0x4000, 0x20000, 0x100, 0x8000, 0x40000};
    const char *names[] = {"vm_flag_MAP_NORESERVE", "vm_flag_MAP_STACK", "vm_flag_MAP_GROWSDOWN", "vm_flag_MAP_POPULATE", "vm_flag_MAP_HUGETLB"};
    for (int i = 0; i < 5; ++i) {
        long r = RAW(9, 0, 4096, 3, 0x22 | flags[i], -1, 0);
        CHECK(names[i], r > 0);
        if (r > 0) munmap((void *)r, 4096);
        else detail(names[i], r, 0);
    }
    p = mmap(0, 4096, 3, 0x22, -1, 0);
    if (p != MAP_FAILED) {
        unsigned char vec;
        CHECK("vm_mincore", mincore(p, 4096, &vec) == 0);
        RESULT("vm_madv_free", RAW(28, p, 4096, 8, 0, 0, 0), 0);
        RESULT("vm_madv_hugepage", RAW(28, p, 4096, 14, 0, 0, 0), 0);
        RESULT("vm_mlock", RAW(149, p, 4096, 0, 0, 0, 0), 0);
        long moved = RAW(25, p, 4096, 8192, 1, 0, 0);
        CHECK("vm_mremap", moved > 0);
        if (moved > 0) munmap((void *)moved, 8192); else munmap(p, 4096);
    }
    DEFER("vm_oom_recovery_refcount_stress_smp_shootdown_and_topdown_layout");
    return finish();
}
