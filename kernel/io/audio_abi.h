#pragma once

#include <cstddef>
#include <cstdint>

namespace AudioABI {

constexpr uint32_t VERSION = 1;

constexpr uint32_t FORMAT_S16_LE = 1;

constexpr uint32_t STATE_ACCEPTING = 0;
constexpr uint32_t STATE_STOPPED = 1;
constexpr uint32_t STATE_FAILED = 2;

constexpr uint32_t FLAG_SOFTWARE_ONLY = 1u << 0;
constexpr uint32_t FLAG_CLOSED = 1u << 1;

struct Info {
  uint32_t version;
  uint32_t struct_bytes;

  uint32_t sample_rate;
  uint32_t channels;
  uint32_t sample_format;
  uint32_t frame_bytes;

  uint32_t capacity_frames;
  uint32_t reserved_frames;

  uint64_t generation;

  uint32_t state;
  uint32_t flags;

  uint64_t reserved[2];
};

static_assert(sizeof(Info) == 64);
static_assert(offsetof(Info, generation) == 32);
static_assert(offsetof(Info, reserved) == 48);

// Project-specific requests using the Linux ioctl encoding:
// GET_INFO_V1 = _IOR('A', 1, Info)
// STOP        = _IO('A', 2)
constexpr uint32_t GET_INFO_V1 = 0x80404101;
constexpr uint32_t STOP = 0x00004102;

} // namespace AudioABI
