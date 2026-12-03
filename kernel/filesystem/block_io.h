#pragma once

#include "lib/debug.h"
#include "async/sync.h"
#include <cstdint>

// Fixed power-of-two blocks.
// Caller handles locking and bounds.
class BlockIO {
public:
  const uint32_t block_size;
  BlockIO(uint32_t block_size) : block_size(block_size) {}
  virtual ~BlockIO() {}

  // get number of bytes
  virtual sync<uint32_t> size_in_bytes() = 0;

  // get number of blocks
  sync<uint32_t> size_in_blocks() {
    co_return ((co_await size_in_bytes() + block_size - 1) / block_size);
  }

  // Read a block and put its bytes in the given buffer
  virtual sync<void> read_block(uint32_t block_number, char *buffer) = 0;

  virtual sync<void> write_block(uint32_t block_number, const char *buffer) = 0;

  virtual sync<int64_t> write(uint32_t offset, uint32_t n, const char *buffer);

  virtual sync<int64_t> write_all(uint32_t offset, uint32_t n, const char *buffer);

  // Byte count, zero EOF, negative error
  virtual sync<int64_t> read(uint32_t offset, uint32_t n, char *buffer);

  virtual sync<int64_t> read_all(uint32_t offset, uint32_t n, char *buffer);

  virtual sync<void> flush() { co_return; }

  template <typename T> sync<void> read(uint32_t offset, T &thing) {
    auto cnt = co_await read_all(offset, sizeof(T), (char *)&thing);
    ASSERT(cnt == sizeof(T));
  }
  template <typename T> sync<void> write(uint32_t offset, T &thing) {
    auto cnt = co_await write_all(offset, sizeof(T), (char *)&thing);
    ASSERT(cnt == sizeof(T));
  }
};
