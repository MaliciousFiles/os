#pragma once

#include <cstddef>
#include <cstdint>

#include "async/atomic.h"
#include "async/interruptible.h"
#include "async/sync.h"
#include "syscall.h"

class PlaybackState {
public:
  static constexpr uint32_t CAPACITY_FRAMES = 4096;

  static constexpr uint32_t PERIOD_COUNT = 4;
  static constexpr uint32_t FRAMES_PER_PERIOD = 1024;

  struct PCMFrame {
    int16_t left;
    int16_t right;
  };

  static_assert(sizeof(PCMFrame) == 4);
  static_assert(PERIOD_COUNT > 0);
  static_assert(PERIOD_COUNT * FRAMES_PER_PERIOD == CAPACITY_FRAMES);

  enum class BufferState {
    FREE,
    FILLING,
    READY,
    CONSUMER_OWNED,
  };

  enum class Phase { ACCEPTING, STOPPED, FAILED };

  struct Ticket {
    uint64_t gen = 0;
    uint64_t seq = 0;
    uint32_t slot = 0;
  };

  struct ConsumerBuffer {
    Ticket ticket{};
    const PCMFrame *data = nullptr;
    uint32_t frame_count = 0;
  };

  struct Snapshot {
    Phase phase;
    uint64_t generation;
    uint32_t capacity_frames;
    uint32_t reserved_frames;
  };

private:
  SpinLock lock_;
  impl::SignalEvent writable_;

  Phase phase_ = Phase::ACCEPTING;
  uint64_t generation_ = 1;
  uint32_t reserved_frames_ = 0;

  struct Period {
    PCMFrame data[FRAMES_PER_PERIOD]{};
    BufferState state = BufferState::FREE;
    uint64_t sequence = 0;
    uint32_t valid_frames = 0;
  };

  Period periods[PERIOD_COUNT]{};

  uint32_t ready_slots_[PERIOD_COUNT]{};
  uint32_t ready_head_ = 0;
  uint32_t ready_count_ = 0;

public:
  PlaybackState() = default;

  // no copy or move
  PlaybackState(const PlaybackState &) = delete;
  PlaybackState &operator=(const PlaybackState &) = delete;

  Snapshot snapshot() {
    LockGuard guard{lock_};

    return {
        phase_,
        generation_,
        CAPACITY_FRAMES,
        reserved_frames_,
    };
  }

  sync<int64_t> reserve(uint64_t expected_gen, uint32_t req_frames) {
    if (req_frames == 0)
      co_return 0;

    LockGuard guard{lock_};

    while (phase_ == Phase::ACCEPTING && generation_ == expected_gen &&
           reserved_frames_ == CAPACITY_FRAMES) {
      if (co_await writable_.wait(lock_)) co_return Syscall::EINTR;
    }

    if (generation_ != expected_gen || phase_ == Phase::STOPPED)
      co_return Syscall::EPIPE;

    if (phase_ == Phase::FAILED)
      co_return Syscall::ENODEV;

    uint32_t granted = req_frames < (CAPACITY_FRAMES - reserved_frames_)
                           ? req_frames
                           : (CAPACITY_FRAMES - reserved_frames_);

    reserved_frames_ += granted;

    co_return granted;
  }

  bool release(uint64_t expected_gen, uint32_t frames) {
    LockGuard guard{lock_};

    if (generation_ != expected_gen || frames > reserved_frames_)
      return false;

    reserved_frames_ -= frames;

    if (frames != 0)
      writable_.trigger();

    return true;
  }

  void stop() {
    LockGuard g{lock_};

    if (phase_ == Phase::ACCEPTING) {
      phase_ = Phase::STOPPED;
    }

    writable_.trigger();
  }

  bool fail(uint64_t expected_gen) {
    LockGuard g{lock_};

    if (generation_ != expected_gen || phase_ != Phase::ACCEPTING) {
      return false;
    }

    phase_ = Phase::FAILED;
    writable_.trigger();

    return true;
  }

  bool rearm_after_quiesce() {
    LockGuard g{lock_};

    if (phase_ != Phase::STOPPED)
      return false;

    for (const Period &period : periods) {
      if (period.state == BufferState::FILLING ||
          period.state == BufferState::CONSUMER_OWNED)
        return false;
    }

    generation_++;
    reserved_frames_ = 0;

    ready_head_ = 0;
    ready_count_ = 0;

    for (Period &period : periods) {
      period.state = BufferState::FREE;
      period.valid_frames = 0;
    }

    phase_ = Phase::ACCEPTING;

    writable_.trigger();
    return true;
  }

  sync<int64_t> write_bytes(uint64_t exp_gen, const void *src,
                            uint64_t byte_count) {
    if (byte_count == 0)
      co_return 0;

    if (src == nullptr || byte_count % sizeof(PCMFrame) != 0) {
      co_return Syscall::EINVAL;
    }

    constexpr uint32_t period_bytes = FRAMES_PER_PERIOD * sizeof(PCMFrame);

    const uint32_t count = byte_count < period_bytes
                               ? static_cast<uint32_t>(byte_count)
                               : period_bytes;

    const uint32_t frames = count / sizeof(PCMFrame);

    PCMFrame aligned[FRAMES_PER_PERIOD]{};

    auto *output = reinterpret_cast<unsigned char *>(aligned);

    const auto *input = static_cast<const unsigned char *>(src);

    for (uint32_t i = 0; i < count; i++) {
      output[i] = input[i];
    }

    co_return co_await write_frames(exp_gen, aligned, frames);
  }

  sync<int64_t> write_frames(uint64_t exp_gen, const PCMFrame *src,
                             uint32_t frame_count) {
    if (frame_count == 0)
      co_return 0;
    if (src == nullptr)
      co_return Syscall::EINVAL;

    const uint32_t count =
        frame_count < FRAMES_PER_PERIOD ? frame_count : FRAMES_PER_PERIOD;
    LockGuard g{lock_};

    while (true) {
      if (generation_ != exp_gen || phase_ == Phase::STOPPED) {
        co_return Syscall::EPIPE;
      }

      if (phase_ == Phase::FAILED) {
        co_return Syscall::ENODEV;
      }

      uint32_t slot = PERIOD_COUNT;

      if (reserved_frames_ <= CAPACITY_FRAMES - FRAMES_PER_PERIOD) {
        for (uint32_t i = 0; i < PERIOD_COUNT; ++i) {
          if (periods[i].state == BufferState::FREE) {
            slot = i;
            break;
          }
        }
      }

      if (slot == PERIOD_COUNT) {
        if (co_await writable_.wait(lock_)) co_return Syscall::EINTR;
        continue;
      }

      Period &period = periods[slot];
      period.state = BufferState::FILLING;
      period.sequence++;
      reserved_frames_ += FRAMES_PER_PERIOD;

      for (uint32_t i = 0; i < count; i++) {
        period.data[i] = src[i];
      }

      period.valid_frames = count;
      period.state = BufferState::READY;

      uint32_t tail = (ready_head_ + ready_count_) % PERIOD_COUNT;
      ready_slots_[tail] = slot;
      ready_count_++;

      co_return static_cast<int64_t>(count * sizeof(PCMFrame));
    }
  }

  sync<int64_t> write_period(uint64_t exp_gen, const PCMFrame *src) {
    co_return co_await write_frames(exp_gen, src, FRAMES_PER_PERIOD);
  }

  bool try_take_ready(ConsumerBuffer &out) {
    LockGuard g{lock_};

    if (phase_ != Phase::ACCEPTING || ready_count_ == 0) {
      return false;
    }

    uint32_t slot = ready_slots_[ready_head_];

    ready_head_ = (ready_head_ + 1) % PERIOD_COUNT;
    --ready_count_;

    Period &period = periods[slot];
    period.state = BufferState::CONSUMER_OWNED;

    out.ticket = {generation_, period.sequence, slot};

    out.data = period.data;
    out.frame_count = period.valid_frames;

    return true;
  }

  bool complete_period(const Ticket &ticket) {
    LockGuard g{lock_};

    if (ticket.gen != generation_ || ticket.slot >= PERIOD_COUNT) {
      return false;
    }

    Period &period = periods[ticket.slot];

    if (period.state != BufferState::CONSUMER_OWNED ||
        period.sequence != ticket.seq || reserved_frames_ < FRAMES_PER_PERIOD) {
      return false;
    }

    period.state = BufferState::FREE;
    period.valid_frames = 0;
    reserved_frames_ -= FRAMES_PER_PERIOD;

    writable_.trigger();

    return true;
  }
};
