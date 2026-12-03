#pragma once

#include "async/atomic.h"
#include "async/interruptible.h"
#include "async/spin_lock.h"
#include "async/sync.h"
#include <cstdint>

namespace impl {
  // Built on SignalEvent: a signal or the deadline ends the sleep early
  struct WaitingThread {
    SpinLock spin;
    SignalEvent wakeEvent;
    bool didWakeUp = false;
    uint64_t deadline = 0;

    void wakeup() { LockGuard g{spin}; didWakeUp = true; wakeEvent.trigger(); }
    void reset()  { LockGuard g{spin}; didWakeUp = false; }
    sync<void> sleep_until(uint64_t wakeup_at);
  };
  uint64_t ms_from_now_to_ticks(int64_t rtime_ms);
  bool didDeadlinePass(uint64_t deadline);
}
