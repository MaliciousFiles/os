#pragma once

#include "async/atomic.h"
#include "async/event.h"
#include "async/spin_lock.h"
#include "async/sync.h"
#include <cstdint>

namespace impl {
  struct WaitingThread {
    SpinLock spin;
    Event wakeEvent;
    bool didWakeUp = false;
    uint64_t deadline = 0;
    WaitingThread* next = nullptr;

    void wakeup() { LockGuard g{spin}; didWakeUp = true; wakeEvent.trigger(); }
    void reset()  { LockGuard g{spin}; didWakeUp = false; }
    sync<void> sleep_until(uint64_t wakeup_at);
  };
  uint64_t ms_from_now_to_ticks(int64_t rtime_ms);
  bool didDeadlinePass(uint64_t deadline);
}
