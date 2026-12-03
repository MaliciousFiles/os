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

#include "async/spin_lock.h"
#include "system_main.h"
#include <atomic>
#include <cstdint>
#include <optional>

constexpr static uint64_t LOG_FRAME_SIZE = 12;
constexpr static uint64_t FRAME_SIZE = 1 << LOG_FRAME_SIZE;

class PA;

class Offset {
private:
  static constexpr uint16_t MASK = 0xFFF;
  uint16_t _val;

public:
  inline explicit Offset(const PA &pa);
  inline explicit Offset(const Offset &rhs) : _val(rhs._val) {}
  inline uint16_t offset() const { return _val; }
};

class PPN {
private:
  static constexpr uint64_t MASK = 0xFFFFFFFFFFFF;
  uint64_t _val;

public:
  inline explicit PPN(uint64_t val) : _val(val & MASK) {}
  inline PPN(const PA &pa);
  inline PPN(const PPN &rhs) : _val(rhs._val) {}
  inline PPN &operator=(const PPN &rhs) {
    _val = rhs._val;
    return *this;
  }
  inline uint64_t ppn() const { return _val; }
};

class PA {
private:
  uint64_t _val;

public:
  // constructors
  inline explicit PA(uint64_t val) : _val(val) {}
  inline PA(const PPN &ppn) : _val(ppn.ppn() << LOG_FRAME_SIZE) {}
  inline PA(const PPN &ppn, const Offset &offset)
      : _val(ppn.ppn() << LOG_FRAME_SIZE | offset.offset()) {}
  inline PA(const PA &rhs) : _val(rhs._val) {}

  // getters
  inline uint64_t pa() const { return _val; }
  inline Offset offset() const { return Offset(*this); }
  inline PPN ppn() const { return PPN(*this); }
};

Offset::Offset(const PA &pa) : _val(pa.pa() & MASK) {}
PPN::PPN(const PA &pa) : _val(pa.pa() >> LOG_FRAME_SIZE) {}

extern void do_print(const Offset &offset);
extern void do_print(const PPN &ppn);
extern void do_print(const PA &pa);

class PhysMem {
  struct Frame;

  static constexpr unsigned MAX_CACHED_ORDER = 2;
  static constexpr unsigned CACHE_MAX_FRAMES = 64;
  static constexpr unsigned CACHE_BATCH_FRAMES = 16;

public:
  static constexpr unsigned MAX_ORDER = 9; // 512 base frames, or 2 MiB

  class CoreCache {
    friend class PhysMem;
    struct Lists {
      Frame *clean = nullptr;
      Frame *dirty = nullptr;
    };

    SpinLock lock{};
    Lists lists[MAX_CACHED_ORDER + 1]{};
    // One bit per nonempty dirty list. Idle cores check this before locking.
    std::atomic<unsigned> dirty_orders{0};
    unsigned frame_count = 0; // All lists combined, in 4 KiB frames.
  };

  PhysMem();
  void register_core_cache(uint32_t id, CoreCache &cache);
  PPN alloc(); // Zeroed order-0 frame. Panics on exhaustion.
  PPN allocBelow4G(); // Zeroed order-0 frame below 4 GiB (32-bit DMA).
  std::optional<PPN> try_alloc(unsigned order = 0); // Zeroed block.
  void free(PPN ppn, unsigned order = 0); // Same base and order as allocated.
  void split_allocation(PPN ppn, unsigned order); // Convert an owned block to order-0 frames.
  void zero_cached_frame(); // Idle work. Clears at most one 4 KiB frame.
  uint64_t total_frames() const { return frame_count; }
  uint64_t ppn_index(uint64_t ppn);
  uint64_t allocated(); // Number of base frames handed out and not freed.
  void statistics(uint64_t &total, uint64_t &available);

private:
  struct Range {
    Range *next;
    uint64_t base; // Physical page number.
    uint64_t length; // In base frames.
    uint64_t first_index;
    uint64_t reserved = 0; // Prefix reserved during boot.
  };

  enum class FrameState : uint8_t { Unlisted, Free, Cached, Allocated };

  struct FrameStatus {
    FrameState state = FrameState::Unlisted;
    uint8_t order = 0;
    bool operator==(const FrameStatus &) const = default;
  };

  static_assert(std::atomic<FrameStatus>::is_always_lock_free);

  struct Frame {
    uint64_t ppn;
    Frame *next = nullptr;
    Frame **previous_link = nullptr;
    uint8_t cleared_frames = 0; // Zeroed prefix of a cached block.
    // Checked by both the buddy allocator and caches under different locks.
    std::atomic<FrameStatus> status{};
  };

  Range *ppn_ranges = nullptr;
  Frame *frames = nullptr;
  Frame *free_lists[MAX_ORDER + 1]{};
  uint64_t frame_count = 0;
  CoreCache **core_caches = nullptr;
  uint64_t registered_caches = 0;
  std::atomic<bool> caches_ready{false};
  std::atomic<uint64_t> n_allocated{0};
  SpinLock buddy_lock{};

  PPN reserve_boot_frames(uint64_t bytes);
  uint64_t find_ppn_index(uint64_t ppn) const;
  Frame *find_frame(uint64_t ppn) const;
  void link_free(Frame *frame, unsigned order);
  void unlink_free(Frame *frame);
  void coalesce(Frame *frame, unsigned order);
  Frame *take_buddy_block(unsigned order);

  CoreCache *current_cache() const;
  static void put_cached_block(CoreCache &cache, Frame *frame, unsigned order);
  static Frame *pop_dirty_block(CoreCache &cache, unsigned order);
  static Frame *take_cached_block(CoreCache &cache, unsigned order, bool prefer_clean);
  void refill_cache(CoreCache &cache, unsigned order);
  void drain_cache(CoreCache &cache, unsigned target_frames);
  void drain_all_caches();
  Frame *take_block(unsigned order);
};

extern PhysMem physMem;
