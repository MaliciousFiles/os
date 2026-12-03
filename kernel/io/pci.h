/* Copyright (C) 2025 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include "memory/physmem.h"
#include <cstdint>
#include <optional>

// Legacy PCI configuration ports
namespace PCI {

struct Bar {
  PA pa;
  uint64_t bytes;
};

struct IoBar {
  uint16_t port;
  uint32_t size;
};

class Function {
  uint32_t address; // CONFIG_ADDRESS without the register offset

public:
  Function(uint32_t bus, uint32_t device, uint32_t function);

  // Offset must be 4-byte aligned
  uint32_t read(uint32_t offset) const;
  void write(uint32_t offset, uint32_t value) const;

  uint16_t vendor_id() const { return uint16_t(read(0x00)); }
  uint16_t device_id() const { return uint16_t(read(0x00) >> 16); }

  Bar bar(uint32_t n) const;

  IoBar io_bar(uint32_t n) const;
};

std::optional<Function> find(uint16_t vendor_id, uint16_t device_id);

} // namespace PCI
