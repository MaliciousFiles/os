#pragma once

#include <cstdint>

#include "lib/debug.h"
#include "memory/physmem.h"
#include "memory/vmm.h"

namespace Net {

class NetIf;

// One frame, headroom for prepended headers
struct Packet {
  static constexpr uint32_t CAPACITY = FRAME_SIZE;
  // Ethernet, IPv4 options, TCP options
  static constexpr uint32_t HEADROOM = 160;
  static constexpr uint32_t MAX_PAYLOAD = CAPACITY - HEADROOM;

  NetIf *netif = nullptr; // Receiving interface

  Packet() : frame(physMem.alloc()), buf((uint8_t *)VA{frame}.va()) {}
  ~Packet() { physMem.free(frame); }
  Packet(const Packet &) = delete;
  Packet &operator=(const Packet &) = delete;

  uint8_t *data() { return buf + head; }
  uint32_t length() const { return tail - head; }

  uint8_t *prepend(uint32_t n) {
    ASSERT(n <= head);
    head -= n;
    return buf + head;
  }
  uint8_t *append(uint32_t n) {
    ASSERT(n <= CAPACITY - tail);
    uint8_t *p = buf + tail;
    tail += n;
    return p;
  }
  void strip(uint32_t n) {
    ASSERT(n <= length());
    head += n;
  }
  void truncate(uint32_t n) {
    if (n < length()) tail = head + n;
  }
  void reset(uint32_t headroom = HEADROOM) { head = tail = headroom; }

  PA data_pa() const { return PA{PA{frame}.pa() + head}; }

private:
  PPN frame;
  uint8_t *buf;
  uint32_t head = HEADROOM;
  uint32_t tail = HEADROOM;
};

} // namespace Net
