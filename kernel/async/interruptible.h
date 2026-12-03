#pragma once

#include "lib/handle_queue.h"
#include "system_main.h"

namespace impl {
struct TCB;
struct PCB;

struct WaitKey {
    enum Kind { Sleep, Futex, Event };
    Kind kind = Sleep;
    uint64_t space = 0, address = 0;
    bool operator==(const WaitKey &) const = default;
};

struct SignalWait {
    static SpinLock lock;
    static SignalWait *head;
    SignalWait *next = nullptr;
    coroutine waiting{};
    WaitKey key;
    uint64_t deadline;
    uint32_t bits;
    int64_t result = 0;
    bool suspended = false;
    SpinLock *source;

    SignalWait(WaitKey key = {}, uint64_t deadline = UINT64_MAX,
               uint32_t bits = UINT32_MAX, SpinLock *source = nullptr)
        : key(key), deadline(deadline), bits(bits), source(source) {}
    bool await_ready() { return false; }
    bool arm(std::coroutine_handle<> handle);
    bool await_suspend(std::coroutine_handle<> handle);
    int64_t await_resume();
    // Caller holds lock; unlink before publishing the continuation.
    static void complete(SignalWait **link, int64_t result);
    static uint32_t wake(WaitKey key, uint32_t count = UINT32_MAX, uint32_t bits = UINT32_MAX);
    static void notify(PCB *process);
    static void poll();
};

class SignalEvent {
public:
    SignalWait wait(SpinLock &source, uint64_t deadline = UINT64_MAX) {
        return {{WaitKey::Event, 0, uintptr_t(this)}, deadline, UINT32_MAX, &source};
    }
    void trigger() { SignalWait::wake({WaitKey::Event, 0, uintptr_t(this)}); }
};
}
