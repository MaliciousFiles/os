#pragma once

#include "async/atomic.h"
#include "async/poll_queue.h"
#include "async/spin_lock.h"
#include "structures/pcb.h"
#include "syscall.h"

namespace impl {
class EventFd: public OpenFile {
  SpinLock spin;
  SignalEvent change;
  uint64_t pending_wakes;
  bool semaphore;
  static constexpr uint64_t MAX_COUNT = ~uint64_t(0) - 1;

  uint32_t mask_locked() const {
    return (pending_wakes ? Poll::IN | Poll::RDNORM : 0) |
           (pending_wakes < MAX_COUNT ? Poll::OUT | Poll::WRNORM : 0);
  }

public:
  explicit EventFd(uint64_t initial, bool semaphore = false)
      : OpenFile(EVENTFD, true, true), pending_wakes(initial), semaphore(semaphore) {}

  uint32_t poll_mask() override {
    LockGuard g{spin}; return mask_locked();
  }

  sync<int64_t> read(char* buffer, uint64_t len) override {
    LockGuard g{spin};
    if (len < 8) co_return Syscall::EINVAL;
    while (pending_wakes == 0) {
      if (is_nonblocking()) co_return Syscall::EAGAIN;
      if (co_await change.wait(spin)) co_return Syscall::EINTR;
      if (current_thread_dead()) co_return Syscall::EINTR;
    }
    uint64_t val = semaphore ? 1 : pending_wakes; pending_wakes -= val;
    memcpy(buffer, &val, 8); change.trigger(); poll_queue.notify(mask_locked());
    co_return 8;
  }

  sync<int64_t> write(const char* buffer, uint64_t len) override {
    if (len < 8) co_return Syscall::EINVAL;
    uint64_t newVal; memcpy(&newVal, buffer, 8);
    if (newVal == ~uint64_t(0)) co_return Syscall::EINVAL;
    LockGuard g{spin};
    while (newVal > MAX_COUNT - pending_wakes) {
      if (is_nonblocking()) co_return Syscall::EAGAIN;
      if (co_await change.wait(spin)) co_return Syscall::EINTR;
      if (current_thread_dead()) co_return Syscall::EINTR;
    }
    pending_wakes+=newVal; change.trigger();
    poll_queue.notify(mask_locked());
    co_return 8;
  }
};
}
