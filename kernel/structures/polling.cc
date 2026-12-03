#include "polling.h"
#include "async/atomic.h"
#include "async/spin_lock.h"
#include "pcb.h"
#include "system_main.h"
namespace impl {
  uint64_t ms_from_now_to_ticks(int64_t rtime_ms) {
    if (rtime_ms < 0) return 0;
    else return rdtsc() + (uint64_t(rtime_ms) * Sys::tsc_hz) / 1000;
  }
  bool didDeadlinePass(uint64_t deadline) { return deadline != 0 && rdtsc() >= deadline; }

  sync<void> WaitingThread::sleep_until(uint64_t wakeup_at) {
    deadline = wakeup_at;
    spin.lock();
    while (!(didWakeUp || didDeadlinePass(deadline) || current_thread_dead()))
      if (co_await wakeEvent.wait(spin, deadline ? deadline : UINT64_MAX)) break; // EINTR, ETIMEDOUT
    spin.unlock();
  }
}
