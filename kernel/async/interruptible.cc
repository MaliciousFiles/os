#include "interruptible.h"
#include "structures/pcb.h"
#include "machine/x86_64.h"

namespace impl {
SpinLock SignalWait::lock;
SignalWait *SignalWait::head = nullptr;

bool SignalWait::arm(std::coroutine_handle<> handle) {
    waiting = make_coroutine(handle);
    auto *t = waiting.current_thread;
    if (t && (t->zombie || t->signal_pending())) {
        result = Syscall::EINTR;
        return false;
    }
    if (deadline != UINT64_MAX && rdtsc() >= deadline) {
        result = Syscall::ETIMEDOUT;
        return false;
    }
    suspended = true;
    next = head;
    head = this;
    return true;
}

bool SignalWait::await_suspend(std::coroutine_handle<> handle) {
    auto *source_lock = source;
    lock.lock();
    bool suspended = arm(handle);
    lock.unlock();
    if (suspended && source_lock) source_lock->unlock();
    return suspended;
}

int64_t SignalWait::await_resume() {
    if (source && suspended) source->lock();
    return result;
}

void SignalWait::complete(SignalWait **link, int64_t result) {
    auto *w = *link;
    *link = w->next;
    w->result = result;
    auto saved = w->waiting;
    // Another core can resume and destroy w immediately after this enqueue.
    ready_queue.add(saved);
}

uint32_t SignalWait::wake(WaitKey key, uint32_t count, uint32_t bits) {
    LockGuard g{lock};
    uint32_t woke = 0;
    for (auto **p = &head; *p && woke < count;) {
        if ((*p)->key == key && ((*p)->bits & bits)) {
            complete(p, 0);
            ++woke;
        } else p = &(*p)->next;
    }
    return woke;
}

void SignalWait::notify(PCB *process) {
    LockGuard g{lock};
    for (auto **p = &head; *p;) {
        auto *t = (*p)->waiting.current_thread;
        if (t && t->process.operator->() == process && (t->zombie || t->signal_pending()))
            complete(p, Syscall::EINTR);
        else p = &(*p)->next;
    }
}

void SignalWait::poll() {
    LockGuard g{lock};
    uint64_t now = rdtsc();
    for (auto **p = &head; *p;) {
        auto *t = (*p)->waiting.current_thread;
        if (t && (t->zombie || t->signal_pending())) complete(p, Syscall::EINTR);
        else if ((*p)->deadline != UINT64_MAX && now >= (*p)->deadline)
            complete(p, Syscall::ETIMEDOUT);
        else p = &(*p)->next;
    }
}

sync<int64_t> sleep_until(uint64_t deadline) {
    co_return co_await SignalWait{{}, deadline};
}
void poll_sleepers() { SignalWait::poll(); }

}
