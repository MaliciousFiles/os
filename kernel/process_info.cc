#include "process_info.h"
#include "structures/pcb.h"
#include "machine/x86_64.h"

namespace {
constexpr uint32_t RLIMIT_STACK = 3, RLIMIT_NOFILE = 7;
constexpr int PR_GET_DUMPABLE = 3, PR_SET_DUMPABLE = 4;
constexpr int PR_SET_NAME = 15, PR_GET_NAME = 16;
constexpr int PR_SET_NO_NEW_PRIVS = 38, PR_GET_NO_NEW_PRIVS = 39;

bool copy_in(void *dst, uint64_t src, uint64_t len) {
    return src >= VMM::VA_START.va() && src < VMM::VA_END && len <= VMM::VA_END - src &&
           !VMM::copy_user_(dst, (void*)src, len);
}
bool copy_out(uint64_t dst, const void *src, uint64_t len) {
    return dst >= VMM::VA_START.va() && dst < VMM::VA_END && len <= VMM::VA_END - dst &&
           !VMM::copy_user_((void*)dst, src, len);
}
struct Utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };
struct Sysinfo {
    int64_t uptime;
    uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
};
struct Limit { uint64_t current, maximum; };
static_assert(sizeof(Utsname) == 390);
static_assert(sizeof(Sysinfo) == 112);
static_assert(sizeof(Limit) == 16);
}

sync<uint64_t> process_info(impl::TCB *t) {
    auto &c = t->context;
    auto *p = t->process.operator->();
    switch (c.rax) {
    case Syscall::GETUID:
    case Syscall::GETEUID:
    case Syscall::GETGID:
    case Syscall::GETEGID:
        co_return 0;
    case Syscall::UNAME: {
        Utsname name{"Linux", "os_syscalls", "6.8.0", "os_syscalls", "x86_64", "(none)"};
        co_return copy_out(c.rdi, &name, sizeof(name)) ? 0 : Syscall::EFAULT;
    }
    case Syscall::SYSINFO: {
        Sysinfo info{};
        info.uptime = (rdtsc() - Sys::start_tsc) / Sys::tsc_hz;
        physMem.statistics(info.totalram, info.freeram);
        info.mem_unit = 1;
        info.procs = std::min<uint64_t>(impl::PCB::process_count(), UINT16_MAX);
        co_return copy_out(c.rdi, &info, sizeof(info)) ? 0 : Syscall::EFAULT;
    }
    case Syscall::SCHED_GETAFFINITY: {
        int32_t tid = c.rdi;
        if (tid < 0) co_return Syscall::ESRCH;
        auto target = tid ? impl::PCB::find_thread(tid) : StrongRef<impl::TCB>{t->self};
        if (target == nullptr) co_return Syscall::ESRCH;
        uint64_t bytes = ((Sys::core_count + 63) / 64) * sizeof(uint64_t);
        if (c.rsi < bytes) co_return Syscall::EINVAL;
        for (uint64_t i = 0; i < bytes / 8; ++i) {
            uint64_t remaining = Sys::core_count - i * 64;
            uint64_t word = remaining >= 64 ? UINT64_MAX : (uint64_t{1} << remaining) - 1;
            if (!copy_out(c.rdx + i * 8, &word, sizeof(word))) co_return Syscall::EFAULT;
        }
        co_return bytes;
    }
    case Syscall::PRCTL: {
        switch (int32_t(c.rdi)) {
        case PR_SET_NAME: {
            char name[16]{};
            for (uint64_t i = 0; i < 15; ++i) {
                if (!copy_in(name + i, c.rsi + i, 1)) co_return Syscall::EFAULT;
                if (!name[i]) break;
            }
            LockGuard g{p->signal_lock};
            memcpy(t->name, name, sizeof(name));
            co_return 0;
        }
        case PR_GET_NAME: {
            char name[16];
            { LockGuard g{p->signal_lock}; memcpy(name, t->name, sizeof(name)); }
            co_return copy_out(c.rsi, name, sizeof(name)) ? 0 : Syscall::EFAULT;
        }
        case PR_GET_DUMPABLE: { LockGuard g{p->limit_lock}; co_return p->dumpable; }
        case PR_SET_DUMPABLE: {
            if (c.rsi > 1) co_return Syscall::EINVAL;
            LockGuard g{p->limit_lock};
            p->dumpable = c.rsi;
            co_return 0;
        }
        case PR_SET_NO_NEW_PRIVS: {
            if (c.rsi != 1 || c.rdx || c.r10 || c.r8) co_return Syscall::EINVAL;
            LockGuard g{p->limit_lock};
            t->no_new_privs = 1;
            co_return 0;
        }
        case PR_GET_NO_NEW_PRIVS: {
            if (c.rsi || c.rdx || c.r10 || c.r8) co_return Syscall::EINVAL;
            LockGuard g{p->limit_lock};
            co_return t->no_new_privs;
        }
        default: co_return Syscall::EINVAL;
        }
    }
    case Syscall::PRLIMIT64: {
        int32_t pid = c.rdi;
        uint32_t resource = c.rsi;
        if (resource >= 16) co_return Syscall::EINVAL;
        if (pid < 0) co_return Syscall::ESRCH;
        auto target = pid ? impl::PCB::find_process(pid) : StrongRef<impl::PCB>{p->self};
        if (target == nullptr) co_return Syscall::ESRCH;
        if (resource != RLIMIT_STACK && resource != RLIMIT_NOFILE) co_return Syscall::EINVAL;
        Limit update{}, old{};
        if (c.rdx && !copy_in(&update, c.rdx, sizeof(update))) co_return Syscall::EFAULT;
        if (c.rdx && update.current > update.maximum) co_return Syscall::EINVAL;
        {
            auto &table = target->fd_table;
            SpinLock &lock = resource == RLIMIT_STACK ? target->limit_lock : table.lock;
            LockGuard g{lock};
            old = resource == RLIMIT_STACK ? Limit{target->stack_soft, target->stack_hard}
                                : Limit{table.soft_limit, table.hard_limit};
            if (c.rdx) {
                uint64_t ceiling = resource == RLIMIT_STACK ? impl::MAX_STACK_SIZE : impl::FileDescriptorTable::MAX_FDS;
                if (update.maximum > ceiling) co_return Syscall::EPERM;
                if (resource == RLIMIT_STACK) {
                    target->stack_soft = update.current;
                    target->stack_hard = update.maximum;
                } else {
                    table.soft_limit = update.current;
                    table.hard_limit = update.maximum;
                }
            }
        }
        if (c.r10 && !copy_out(c.r10, &old, sizeof(old))) co_return Syscall::EFAULT;
        co_return 0;
    }
    default: co_return Syscall::ENOSYS;
    }
}
