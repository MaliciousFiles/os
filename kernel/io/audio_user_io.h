#pragma once

#include <cstdint>

#include "io/playback_state.h"
#include "memory/vmm.h"
#include "syscall.h"

namespace impl {
bool current_thread_dead();
};

inline sync<int64_t> audio_write_from_user(PlaybackState &playback,
                                           uint64_t gen, const char *user_src,
                                           uint64_t byte_count) {
  constexpr uint64_t bytes_per_frame = sizeof(PlaybackState::PCMFrame);

  constexpr uint64_t period_bytes =
      PlaybackState::FRAMES_PER_PERIOD * bytes_per_frame;

  if (byte_count == 0) {
    co_return 0;
  }

  if (byte_count % bytes_per_frame != 0) {
    co_return Syscall::EINVAL;
  }

  const uintptr_t address = reinterpret_cast<uintptr_t>(user_src);

  if (address < VMM::VA_START.va() || address >= VMM::VA_END ||
      byte_count > VMM::VA_END - address) {
    co_return Syscall::EFAULT;
  }

  if (impl::current_thread_dead()) {
    co_return Syscall::ESRCH;
  }

  const uint64_t wanted = byte_count < period_bytes ? byte_count : period_bytes;

  unsigned char bounce[period_bytes];

  const uint64_t left = VMM::copy_user_(bounce, user_src, wanted);

  const uint64_t copied = wanted - left;

  if (impl::current_thread_dead()) {
    co_return Syscall::ESRCH;
  }

  const uint64_t complete = copied - copied % bytes_per_frame;

  if (complete == 0) {
    co_return Syscall::EFAULT;
  }

  co_return co_await playback.write_bytes(gen, bounce, complete);
}
