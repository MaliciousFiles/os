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

#include "filesystem/block_io.h"
#include "io/pci.h"
#include "async/sync.h"

// Disk image backed by QEMU ivshmem
class RamDisk : public BlockIO {
private:
  char *const data;
  const uint32_t bytes;
  const uint64_t delay;

  RamDisk(PCI::Bar bar, uint64_t delay);

public:
  explicit RamDisk(uint64_t delay);
  ~RamDisk() = default;

  sync<uint32_t> size_in_bytes() override;
  sync<void> read_block(uint32_t block, char *buffer) override;
  sync<void> write_block(uint32_t block, const char *buffer) override;
};
