#pragma once

#include "async/async.h"
#include "structures/pcb.h"

namespace impl {
struct KernelTimespec { int64_t sec, nsec; };
struct KernelItimerspec { KernelTimespec interval, value; };

// Both callers have a result smaller than uint64_t. Use x86's 128/64 divide
// without depending on libgcc's __udivti3 in this freestanding kernel.
inline uint64_t time_mul_div(uint64_t a, uint64_t b, uint64_t divisor) {
  __uint128_t product = __uint128_t(a) * b;
  uint64_t quotient, remainder;
  asm("divq %4" : "=a"(quotient), "=d"(remainder)
      : "a"(uint64_t(product)), "d"(uint64_t(product >> 64)), "r"(divisor));
  return quotient;
}

inline bool timespec_ticks(KernelTimespec ts, uint64_t &ticks) {
  if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) return false;
  uint64_t seconds;
  if (__builtin_mul_overflow(uint64_t(ts.sec), Sys::tsc_hz, &seconds)) return false;
  uint64_t fraction = time_mul_div(ts.nsec, Sys::tsc_hz, 1000000000);
  return !__builtin_add_overflow(seconds, fraction, &ticks);
}

inline KernelTimespec ticks_timespec(uint64_t ticks) {
  return {int64_t(ticks / Sys::tsc_hz), int64_t(time_mul_div(ticks % Sys::tsc_hz, 1000000000, Sys::tsc_hz))};
}

class TimerFd final : public OpenFile {
  SpinLock lock;
  Event changed;
  uint64_t due = 0, interval = 0, expirations = 0;
  bool pending = false, closed = false;
  StrongRef<OpenFile> timer_ref;
  struct Timer final : TimerNode {
    TimerFd *owner;
    explicit Timer(TimerFd *owner) : owner(owner) {}
    void fire() override { run_timer(owner->timer_ref); }
  } timer{this};

  static async<void> run_timer(StrongRef<OpenFile> ref) {
    auto *s = static_cast<TimerFd *>(ref.operator->());
    LockGuard g{s->lock};
    s->pending = false;
    s->timer_ref = nullptr;
    s->update();
    s->arm();
    co_return;
  }
  void update() {
    uint64_t now = rdtsc();
    if (!due || due > now) return;
    uint64_t count = interval ? 1 + (now - due) / interval : 1;
    expirations = count > ~uint64_t(0) - expirations ? ~uint64_t(0) : expirations + count;
    uint64_t step;
    if (!interval || __builtin_mul_overflow(count, interval, &step) ||
        __builtin_add_overflow(due, step, &due)) due = 0;
    changed.trigger();
    poll_queue.notify(Poll::IN | Poll::RDNORM);
  }
  void arm() {
    if (closed || !due) return;
    if (!pending) {
      timer_ref = StrongRef<OpenFile>{self};
      pending = true;
      timer_insert(&timer, due);
    } else timer_move(&timer, due);
  }
  KernelItimerspec snapshot() {
    update();
    uint64_t now = rdtsc();
    return {ticks_timespec(interval), ticks_timespec(due > now ? due - now : 0)};
  }

public:
  const int clock;
  explicit TimerFd(int clock) : OpenFile(TIMERFD, true, false), clock(clock) {}
  uint32_t poll_mask() override {
    LockGuard g{lock};
    update();
    return expirations ? Poll::IN | Poll::RDNORM : 0;
  }
  sync<uint64_t> read(char *buffer, uint64_t len) override {
    if (len < 8) co_return Syscall::EINVAL;
    LockGuard g{lock};
    update();
    while (!expirations) {
      if (is_nonblocking()) co_return Syscall::EAGAIN;
      co_await changed.wait(lock);
      if (current_thread_dead()) co_return Syscall::EINTR;
      update();
    }
    memcpy(buffer, &expirations, 8);
    expirations = 0;
    poll_queue.notify(0);
    co_return 8;
  }
  int64_t set(int flags, KernelItimerspec value, KernelItimerspec &old) {
    if (flags & ~3) return Syscall::EINVAL;
    uint64_t ticks, every;
    if (!timespec_ticks(value.value, ticks) || !timespec_ticks(value.interval, every)) return Syscall::EINVAL;
    if (value.value.sec || value.value.nsec) ticks = std::max<uint64_t>(ticks, 1);
    if (value.interval.sec || value.interval.nsec) every = std::max<uint64_t>(every, 1);
    if (ticks && (flags & 1)) {
      if (clock == 0) {
        // CLOCK_REALTIME is boot epoch + elapsed TSC. The clock cannot be set.
        __int128 epoch = __int128(Sys::boot_unix_time) * Sys::tsc_hz;
        __int128 at = __int128(ticks) - epoch + Sys::start_tsc;
        if (at > __int128(~uint64_t(0))) return Syscall::EINVAL;
        ticks = at > 0 ? uint64_t(at) : 1;
      } else {
        if (__builtin_add_overflow(ticks, Sys::start_tsc, &ticks)) return Syscall::EINVAL;
      }
    } else if (ticks && __builtin_add_overflow(ticks, rdtsc(), &ticks)) return Syscall::EINVAL;
    LockGuard g{lock};
    old = snapshot();
    due = ticks; interval = every; expirations = 0;
    if (pending && timer_remove(&timer)) { pending = false; timer_ref = nullptr; }
    poll_queue.notify(0);
    update();
    arm();
    return 0;
  }
  KernelItimerspec get() { LockGuard g{lock}; return snapshot(); }
  sync<void> close_cleanup() override {
    LockGuard g{lock};
    closed = true; due = 0;
    if (pending && timer_remove(&timer)) { pending = false; timer_ref = nullptr; }
    co_return;
  }
};
} // namespace impl
