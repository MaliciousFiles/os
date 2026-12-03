#pragma once

#include "async/atomic.h"
#include "async/poll_queue.h"
#include "async/spin_lock.h"
#include "structures/pcb.h"
#include "syscall.h"

namespace impl {
class EventFd: public OpenFile {
  SpinLock spin;
  Event change;
  uint64_t pending_wakes;

public:
  explicit EventFd(uint64_t initial) : OpenFile(EVENTFD, true, true), pending_wakes(initial) {}

  uint32_t poll_mask() override {
    LockGuard g{spin}; return pending_wakes > 0 ? (Poll::IN | Poll::RDNORM) : (Poll::OUT | Poll::WRNORM);
  }

  sync<uint64_t> read(char* buffer, uint64_t len) override {
    LockGuard g{spin};
    if (len < 8) co_return Syscall::EINVAL;
    while (pending_wakes == 0) {
      if (is_nonblocking()) co_return Syscall::EAGAIN;
      else co_await change.wait(spin);
      if (current_thread_dead()) co_return Syscall::EINTR;
    }
    uint64_t val = pending_wakes; pending_wakes = 0;
    memcpy(buffer, &val, 8); poll_queue.notify(Poll::OUT | Poll::WRNORM);
    co_return 8;
  }

  sync<uint64_t> write(char* buffer, uint64_t len) override {
    if (len < 8) co_return Syscall::EINVAL; // LockGuard g{spin};
    uint64_t newVal; memcpy(&newVal, buffer, 8);
    LockGuard g{spin};
    pending_wakes+=newVal; change.trigger();
    poll_queue.notify(Poll::IN | Poll::RDNORM | Poll::OUT | Poll::WRNORM);
    co_return 8;
  }
};
}
