#include "polling.h"
#include "async/atomic.h"
#include "async/spin_lock.h"
#include "pcb.h"
#include "system_main.h"
namespace impl {
  static SpinLock timeout_spin;
  static WaitingThread* waiters = nullptr;
  uint64_t ms_from_now_to_ticks(int64_t rtime_ms) {
    if (rtime_ms < 0) return 0;
    else return rdtsc() + (uint64_t(rtime_ms) * Sys::tsc_hz) / 1000;
  }
  bool didDeadlinePass(uint64_t deadline) { return deadline != 0 && rdtsc() >= deadline; }
  static void add_to_timeouts(WaitingThread* thread) {
    LockGuard g{timeout_spin}; thread->next = waiters; waiters = thread;
  }

  static void remove_from_timeouts(WaitingThread* thread) {
    LockGuard g{timeout_spin}; WaitingThread* previous = nullptr, *current = waiters;
    while (current != nullptr) {
      if (current == thread) {
        if (previous != nullptr) previous->next = current->next;
        else waiters = current->next;
        return;
      } else { previous = current; current = current->next; }
    }
  }

  sync<void> WaitingThread::sleep_until(uint64_t wakeup_at) {
    deadline = wakeup_at;
    if (deadline != 0) add_to_timeouts(this);
    spin.lock();
    while (!(didWakeUp || didDeadlinePass(deadline) || current_thread_dead()))
      co_await wakeEvent.wait(spin);
    spin.unlock();
    if (deadline != 0) remove_from_timeouts(this);
  }

  void wake_expired_threads() {
    LockGuard g{timeout_spin}; WaitingThread* preivous = nullptr, *current = waiters;
    while (current != nullptr) {
      WaitingThread* next = current->next;
      if (current->deadline <= rdtsc()) {
        if (preivous != nullptr) preivous->next = current -> next;
        else waiters = current->next;
        current->wakeup();
      } else preivous = current;
      current = next;
    }
  }
}
