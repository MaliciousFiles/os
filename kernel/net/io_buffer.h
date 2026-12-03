#pragma once

#include <cstdint>

#include "memory/physmem.h"

namespace Net {

// Copy user memory outside socket locks.
// Waiting receivers allocate no frames.
class IoBuffer {
public:
  static constexpr uint64_t FRAMES = 16;
  static constexpr uint64_t MAX = FRAMES * FRAME_SIZE; // Fits whole UDP datagram

  explicit IoBuffer(uint64_t size);
  ~IoBuffer();
  IoBuffer(const IoBuffer &) = delete;
  IoBuffer &operator=(const IoBuffer &) = delete;

  uint64_t size() const { return bytes; }

  // [off, off + n) must be within size()
  void write(uint64_t off, const void *src, uint64_t n);
  void read(uint64_t off, void *dst, uint64_t n) const; // never-written bytes read as 0

  // Short copy indicates user fault
  uint64_t copy_from_user(const char *user, uint64_t n);
  uint64_t copy_to_user(char *user, uint64_t n) const;

private:
  char *frame(uint64_t i);
  char *frames[FRAMES]{};
  uint64_t bytes;
};

} // namespace Net
