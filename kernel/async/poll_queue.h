#pragma once

#include <cstdint>

#include "async/spin_lock.h"

// Subscribe before checking readiness.
// Acquire file, queue, then waiter locks.
// Callbacks must not block or reenter files.
namespace Poll {
// Linux poll and epoll bits
constexpr uint32_t IN = 0x001;
constexpr uint32_t PRI = 0x002;
constexpr uint32_t OUT = 0x004;
constexpr uint32_t ERR = 0x008;
constexpr uint32_t HUP = 0x010;
constexpr uint32_t NVAL = 0x020;
constexpr uint32_t RDNORM = 0x040;
constexpr uint32_t RDBAND = 0x080;
constexpr uint32_t WRNORM = 0x100;
constexpr uint32_t WRBAND = 0x200;
constexpr uint32_t RDHUP = 0x2000;
} // namespace Poll

class PollQueue;

class PollWaiter {
  friend class PollQueue;
  PollWaiter *prev = nullptr;
  PollWaiter *next = nullptr;
  bool linked = false;

public:
  virtual ~PollWaiter() = default;

  virtual void wake(uint32_t mask) = 0;

  // Already unlinked before callback
  virtual void file_closed() {}
};

class PollQueue {
  SpinLock lock;
  PollWaiter *head = nullptr;

public:
  PollQueue() = default;
  PollQueue(const PollQueue &) = delete;
  PollQueue &operator=(const PollQueue &) = delete;

  ~PollQueue() {
    LockGuard g{lock};
    while (head) {
      PollWaiter *w = head;
      unlink(w);
      w->file_closed();
    }
  }

  void add(PollWaiter *w) {
    LockGuard g{lock};
    if (w->linked) return;
    w->prev = nullptr;
    w->next = head;
    if (head) head->prev = w;
    head = w;
    w->linked = true;
  }

  bool remove(PollWaiter *w) {
    LockGuard g{lock};
    if (!w->linked) return false;
    unlink(w);
    return true;
  }

  void notify(uint32_t mask) {
    LockGuard g{lock};
    for (PollWaiter *w = head; w; w = w->next) w->wake(mask);
  }

private:
  void unlink(PollWaiter *w) {
    if (w->prev) w->prev->next = w->next;
    else head = w->next;
    if (w->next) w->next->prev = w->prev;
    w->prev = w->next = nullptr;
    w->linked = false;
  }
};
