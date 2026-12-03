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

#include "physmem.h"

#include "machine/limine++.h"
#include "machine/limine.h"
#include "lib/print.h"
#include "structures/ccb.h"
#include "vmm.h"
#include <cstdint>
#include <new>

using namespace limine;

namespace impl {

[[gnu::section(
    ".limine_requests")]] static constexpr volatile MemMap limine_memmap{};

#if 0
static char const *memmap_type_names[] = {"Usable",
                                          "Reserved",
                                          "AcpiReclaimable",
                                          "AcpiNvs",
                                          "BadMemory",
                                          "BootloaderReclaimable",
                                          "ExecutableAndModules",
                                          "Framebuffer",
                                          "AcpiTables"};
#endif

} // namespace impl

void do_print(const PPN &ppn) {
  do_print("PPN(");
  do_print(ppn.ppn());
  do_print(")");
}

void do_print(const PA &pa) {
  do_print("PA(");
  do_print(pa.pa());
  do_print(")");
}

void do_print(const Offset &offset) {
  do_print("Offset(");
  do_print(offset.offset());
  do_print(")");
}

static constexpr uint64_t block_frames(unsigned order) {
  return uint64_t{1} << order;
}

static void clear_frames(uint64_t ppn, uint64_t count) {
  memset(VA(PPN{ppn}), 0, count * FRAME_SIZE);
}

PhysMem::PhysMem() {
  if (Sys::core_count != 0) core_caches = new CoreCache *[Sys::core_count]{};

  auto *map = impl::limine_memmap.response;
  if (!map) return;

  for (uint64_t i = 0; i < map->entry_count; i++) {
    auto const *entry = map->entries[i];
    if (entry->type != LIMINE_MEMMAP_USABLE) continue;

    uint64_t first = entry->base / FRAME_SIZE + (entry->base % FRAME_SIZE != 0);
    uint64_t end = (entry->base + entry->length) / FRAME_SIZE;
    if (first >= end) continue;

    ppn_ranges = new Range{ppn_ranges, first, end - first, frame_count};
    frame_count += end - first;
  }

  KPRINT("available memory: ?\n", Dec(frame_count * FRAME_SIZE));
  if (frame_count == 0) return;

  frames = VA(reserve_boot_frames(frame_count * sizeof(Frame)));
  VMM::present_ptes = VA(reserve_boot_frames(2 * frame_count * sizeof(uint16_t)));
  VMM::frame_refs = VMM::present_ptes + frame_count;
  for (uint64_t i = 0; i < 2 * frame_count; i++) VMM::present_ptes[i] = 0;

  for (auto *range = ppn_ranges; range; range = range->next) {
    for (uint64_t i = 0; i < range->length; i++) {
      new (frames + range->first_index + i) Frame{.ppn = range->base + i};
    }
  }

  for (auto *range = ppn_ranges; range; range = range->next) {
    uint64_t end = range->base + range->length;
    for (uint64_t ppn = range->base + range->reserved; ppn < end;) {
      unsigned order = 0;
      while (order < MAX_ORDER && block_frames(order + 1) <= end - ppn &&
             (ppn & (block_frames(order + 1) - 1)) == 0) {
        ++order;
      }
      coalesce(frames + range->first_index + (ppn - range->base), order);
      ppn += block_frames(order);
    }
  }
}

void PhysMem::register_core_cache(uint32_t id, CoreCache &cache) {
  LockGuard guard{buddy_lock};
  ASSERT(id < Sys::core_count && core_caches[id] == nullptr);
  core_caches[id] = &cache;
  if (++registered_caches == Sys::core_count) {
    // Every core has installed its GS base and published its cache pointer.
    caches_ready.store(true, std::memory_order_release);
  }
}

PPN PhysMem::reserve_boot_frames(uint64_t bytes) {
  uint64_t count = bytes / FRAME_SIZE + (bytes % FRAME_SIZE != 0);
  for (auto *range = ppn_ranges; range; range = range->next) {
    if (count <= range->length - range->reserved) {
      PPN base{range->base + range->reserved};
      range->reserved += count;
      return base;
    }
  }
  KPANIC("Not enough contiguous memory for frame metadata (? bytes required)\n", bytes);
}

uint64_t PhysMem::find_ppn_index(uint64_t ppn) const {
  for (auto *range = ppn_ranges; range; range = range->next) {
    if (ppn >= range->base && ppn - range->base < range->length) {
      return range->first_index + (ppn - range->base);
    }
  }
  return frame_count;
}

PPN PhysMem::allocBelow4G() {
  // The buddy allocator has no address-constrained path: set aside frames
  // above 4 GiB (linked through their own memory) until one is below.
  constexpr uint64_t limit = (UINT64_C(1) << 32) >> LOG_FRAME_SIZE;
  uint64_t rejected = 0;
  std::optional<PPN> page;
  while ((page = try_alloc()) && page->ppn() >= limit) {
    *(uint64_t *)VA{PA{*page}}.va() = rejected;
    rejected = page->ppn();
  }
  while (rejected) {
    uint64_t next = *(uint64_t *)VA{PA{PPN{rejected}}}.va();
    free(PPN{rejected});
    rejected = next;
  }
  if (!page) KPANIC("?\n", "out of frames below 4 GiB");
  return *page;
}

uint64_t PhysMem::ppn_index(uint64_t ppn) {
  uint64_t index = find_ppn_index(ppn);
  if (index == frame_count) KPANIC("PPN not in usable memmap: ?\n", ppn);
  return index;
}

PhysMem::Frame *PhysMem::find_frame(uint64_t ppn) const {
  uint64_t index = find_ppn_index(ppn);
  return index == frame_count ? nullptr : frames + index;
}

void PhysMem::link_free(Frame *frame, unsigned order) {
  ASSERT(frame->status.load(std::memory_order_relaxed).state == FrameState::Unlisted);
  // The merged block can include dirty frames, so discard cached zeroing progress.
  frame->cleared_frames = 0;
  frame->status.store({FrameState::Free, uint8_t(order)}, std::memory_order_relaxed);
  frame->next = free_lists[order];
  frame->previous_link = &free_lists[order];
  if (frame->next) frame->next->previous_link = &frame->next;
  free_lists[order] = frame;
}

void PhysMem::unlink_free(Frame *frame) {
  ASSERT(frame->status.load(std::memory_order_relaxed).state == FrameState::Free);
  *frame->previous_link = frame->next;
  if (frame->next) frame->next->previous_link = frame->previous_link;
  frame->next = nullptr;
  frame->previous_link = nullptr;
  frame->status.store({}, std::memory_order_relaxed);
}

void PhysMem::coalesce(Frame *frame, unsigned order) {
  while (order < MAX_ORDER) {
    // Only blocks on the buddy lists can merge. Cached blocks must be drained first.
    auto *buddy = find_frame(frame->ppn ^ block_frames(order));
    FrameStatus free_status{FrameState::Free, uint8_t(order)};
    if (!buddy || buddy->status.load(std::memory_order_relaxed) != free_status) break;

    unlink_free(buddy);
    if (buddy->ppn < frame->ppn) frame = buddy;
    ++order;
  }
  link_free(frame, order);
}

PhysMem::Frame *PhysMem::take_buddy_block(unsigned order) {
  unsigned available = order;
  while (available <= MAX_ORDER && !free_lists[available]) ++available;
  if (available > MAX_ORDER) return nullptr;

  auto *frame = free_lists[available];
  unlink_free(frame);
  while (available > order) {
    --available;
    auto *right = find_frame(frame->ppn + block_frames(available));
    ASSERT(right != nullptr);
    link_free(right, available);
  }
  return frame;
}

PhysMem::CoreCache *PhysMem::current_cache() const {
  if (!caches_ready.load(std::memory_order_acquire)) return nullptr;
  return core_caches[impl::CCB::current()->id];
}

void PhysMem::put_cached_block(CoreCache &cache, Frame *frame, unsigned order) {
  auto &dirty = cache.lists[order].dirty;
  if (!dirty) {
    unsigned pending = cache.dirty_orders.load(std::memory_order_relaxed);
    cache.dirty_orders.store(pending | (1u << order), std::memory_order_relaxed);
  }
  frame->cleared_frames = 0;
  frame->status.store({FrameState::Cached, uint8_t(order)}, std::memory_order_relaxed);
  frame->next = dirty;
  dirty = frame;
  cache.frame_count += block_frames(order);
}

PhysMem::Frame *PhysMem::pop_dirty_block(CoreCache &cache, unsigned order) {
  auto &dirty = cache.lists[order].dirty;
  auto *frame = dirty;
  if (!frame) return nullptr;
  dirty = frame->next;
  if (!dirty) {
    unsigned pending = cache.dirty_orders.load(std::memory_order_relaxed);
    cache.dirty_orders.store(pending & ~(1u << order), std::memory_order_relaxed);
  }
  return frame;
}

PhysMem::Frame *PhysMem::take_cached_block(CoreCache &cache, unsigned order, bool prefer_clean) {
  auto &lists = cache.lists[order];
  Frame *frame;
  if (lists.clean && (prefer_clean || !lists.dirty)) {
    frame = lists.clean;
    lists.clean = frame->next;
  } else {
    frame = pop_dirty_block(cache, order);
    if (!frame) return nullptr;
  }
  cache.frame_count -= block_frames(order);
  frame->next = nullptr;
  frame->status.store({}, std::memory_order_relaxed);
  return frame;
}

void PhysMem::zero_cached_frame() {
  auto *cache = current_cache();
  if (!cache || !cache->dirty_orders.load(std::memory_order_relaxed) || !cache->lock.tryLock()) return;

  // A remote drain may have emptied the list while we acquired the lock.
  unsigned pending = cache->dirty_orders.load(std::memory_order_relaxed);
  if (pending) {
    unsigned order = __builtin_ctz(pending);
    auto &lists = cache->lists[order];
    auto *frame = lists.dirty;
    // Keep the frame on the cache list while writing it so a drain cannot
    // return an in-flight block to the buddy allocator.
    clear_frames(frame->ppn + frame->cleared_frames, 1);
    if (++frame->cleared_frames == block_frames(order)) {
      frame = pop_dirty_block(*cache, order);
      frame->next = lists.clean;
      lists.clean = frame;
    }
  }
  cache->lock.unlock();
}

// Transfers take the buddy lock before the cache lock. Local hits need only
// the cache lock and release it before entering the shared allocator.
void PhysMem::refill_cache(CoreCache &cache, unsigned order) {
  LockGuard guard{cache.lock};
  unsigned size = block_frames(order);
  // The caller has already taken one block toward this batch.
  for (unsigned n = size; n < CACHE_BATCH_FRAMES && cache.frame_count + size <= CACHE_MAX_FRAMES;
       n += size) {
    auto *frame = take_buddy_block(order);
    if (!frame) break;
    put_cached_block(cache, frame, order);
  }
}

void PhysMem::drain_cache(CoreCache &cache, unsigned target_frames) {
  for (int order = MAX_CACHED_ORDER; order >= 0 && cache.frame_count > target_frames; --order) {
    while (cache.frame_count > target_frames) {
      auto *frame = take_cached_block(cache, order, /*prefer_clean=*/false);
      if (!frame) break;
      coalesce(frame, order);
    }
  }
}

void PhysMem::drain_all_caches() {
  for (uint64_t i = 0; i < Sys::core_count; ++i) {
    auto &cache = *core_caches[i];
    LockGuard guard{cache.lock};
    drain_cache(cache, 0);
  }
}

PhysMem::Frame *PhysMem::take_block(unsigned order) {
  auto *cache = order <= MAX_CACHED_ORDER ? current_cache() : nullptr;
  if (cache) {
    LockGuard guard{cache->lock};
    if (auto *frame = take_cached_block(*cache, order, /*prefer_clean=*/true)) return frame;
  }

  LockGuard guard{buddy_lock};
  auto *frame = take_buddy_block(order);
  if (!frame && caches_ready.load(std::memory_order_acquire)) {
    drain_all_caches();
    return take_buddy_block(order);
  }
  if (frame && cache) refill_cache(*cache, order);
  return frame;
}

PPN PhysMem::alloc() {
  auto page = try_alloc();
  if (!page) KPANIC("?\n", "out of frames");
  return *page;
}

std::optional<PPN> PhysMem::try_alloc(unsigned order) {
  if (order > MAX_ORDER) return std::nullopt;
  auto *frame = take_block(order);
  if (!frame) return std::nullopt;

  PPN ppn{frame->ppn};
  unsigned cleared = frame->cleared_frames;
  if (cleared < block_frames(order)) {
    clear_frames(frame->ppn + cleared, block_frames(order) - cleared);
  }
  frame->status.store({FrameState::Allocated, uint8_t(order)}, std::memory_order_relaxed);
  n_allocated.fetch_add(block_frames(order), std::memory_order_relaxed);
  return ppn;
}

void PhysMem::free(PPN ppn, unsigned order) {
  auto *frame = find_frame(ppn.ppn());
  FrameStatus allocated_status{FrameState::Allocated, uint8_t(order)};
  if (order > MAX_ORDER || !frame ||
      !frame->status.compare_exchange_strong(allocated_status, {}, std::memory_order_relaxed)) {
    KPANIC("Invalid physical free of ? at order ?\n", ppn, Dec(order));
  }
  unsigned size = block_frames(order);
  n_allocated.fetch_sub(size, std::memory_order_relaxed);

  auto *cache = order <= MAX_CACHED_ORDER ? current_cache() : nullptr;
  if (cache) {
    LockGuard guard{cache->lock};
    if (cache->frame_count + size <= CACHE_MAX_FRAMES) {
      put_cached_block(*cache, frame, order);
      return;
    }
  }

  LockGuard guard{buddy_lock};
  if (cache) {
    LockGuard cache_guard{cache->lock};
    if (cache->frame_count + size > CACHE_MAX_FRAMES) {
      drain_cache(*cache, CACHE_MAX_FRAMES - CACHE_BATCH_FRAMES);
    }
    put_cached_block(*cache, frame, order);
  } else {
    coalesce(frame, order);
  }
}

uint64_t PhysMem::allocated() {
  return n_allocated.load(std::memory_order_relaxed);
}

void PhysMem::split_allocation(PPN ppn, unsigned order) {
  ASSERT(order != 0 && order <= MAX_ORDER);
  LockGuard guard{buddy_lock};
  FrameStatus allocated{FrameState::Allocated, uint8_t(order)};
  auto *head = find_frame(ppn.ppn());
  ASSERT(head && head->status.load(std::memory_order_relaxed) == allocated);
  for (uint64_t i = 0; i < block_frames(order); ++i) {
    auto *frame = find_frame(ppn.ppn() + i);
    ASSERT(frame && (i == 0 || frame->status.load(std::memory_order_relaxed).state == FrameState::Unlisted));
    frame->status.store({FrameState::Allocated, 0}, std::memory_order_relaxed);
  }
}

void PhysMem::statistics(uint64_t &total, uint64_t &available) {
  uint64_t frames = total_frames(), used = std::min(allocated(), frames);
  total = frames * FRAME_SIZE;
  available = (frames - used) * FRAME_SIZE;
}

PhysMem physMem{};
