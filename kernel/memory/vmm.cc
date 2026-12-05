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

#include "vmm.h"
#include "syscall.h"

#include "structures/ccb.h"
#include "filesystem/ext2.h"
#include "structures/idt.h"
#include "machine/machine.h"
#include "structures/pcb.h"
#include "physmem.h"
#include "lib/print.h"
#include "lib/shared.h"
#include <bit>
#include <cstdint>
#include <bits/ranges_base.h>

#include "async/async.h"
#include "structures/tlb.h"
#include "machine/x86_64.h"

namespace impl {

struct PageFaultTrapFrame {
  std::uint64_t rax;
  std::uint64_t rbx;
  std::uint64_t rcx;
  std::uint64_t rdx;
  std::uint64_t rdi;
  std::uint64_t rsi;
  std::uint64_t rbp;
  std::uint64_t r8;
  std::uint64_t r9;
  std::uint64_t r10;
  std::uint64_t r11;
  std::uint64_t r12;
  std::uint64_t r13;
  std::uint64_t r14;
  std::uint64_t r15;
  std::uint64_t error_code;
  std::uint64_t rip;
  std::uint64_t cs;
  std::uint64_t rflags;
  std::uint64_t rsp;
  std::uint64_t ss;
};

} // namespace impl

bool is_canonical(uint64_t va)
{
  int64_t sa = int64_t(va);
  return ((sa << 16) >> 16) == sa;
}

uint64_t VA::check_canonical(uint64_t va) {
  ASSERT(is_canonical(va));
  return va;
}




impl::AddressSpace::AddressSpace(uint64_t cr3) : cr3(cr3)
{
  // load upper half from kernel :)
  memcpy((char*)cr3 + HALF_FRAME,
         (char*)(CCB::current()->kernel_cr3 + Sys::hhdm_offset) + HALF_FRAME,
         HALF_FRAME);
}

static SpinLock address_spaces_lock;
static impl::AddressSpace *address_spaces = nullptr;
// Fork must not publish a copied page table halfway through an invalidation.
static BlockingLock fork_truncate_lock;

struct LockedAddressSpaces {
  struct Space {
    Space *next;
    StrongRef<impl::AddressSpace> as;
    BlockingLock::Proof proof{nullptr};
  };

  Space *head = nullptr;
  BlockingLock::Proof fork_guard{nullptr};

  sync<void> lock() {
    fork_guard = co_await fork_truncate_lock;
    {
      LockGuard guard(address_spaces_lock);
      for (auto *as = address_spaces; as; as = as->next) {
        StrongRef<impl::AddressSpace> hold{as->self};
        if (hold != nullptr) head = new Space{head, hold};
      }
    }
    for (auto *space = head; space; space = space->next) {
      space->proof = co_await space->as->vma_list_lock;
    }
  }

  ~LockedAddressSpaces() {
    while (head) {
      auto *space = head;
      head = head->next;
      delete space;
    }
  }
};

StrongRef<impl::AddressSpace> impl::AddressSpace::create() {
  StrongRef as{new AddressSpace(VA{physMem.alloc()}.va())};
  as->self = as;
  LockGuard g(address_spaces_lock);
  as->next = address_spaces;
  address_spaces = as.operator->();
  return as;
}

impl::AddressSpace::~AddressSpace() {
  LockGuard g(address_spaces_lock);
  auto **p = &address_spaces;
  while (*p != this) p = &(*p)->next;
  *p = next;
}


namespace VMM
{
struct HugeMapping {
  HugeMapping *next;
  uint64_t vpn;
  uint64_t table_ppn;
};

class DeferredFreeList
{
  struct DeferredFree { DeferredFree *next; uint64_t ppn; unsigned order; };

  DeferredFree *deferred_frees = nullptr;
  DeferredFree *anonymous_releases = nullptr;

public:
  struct FileRelease { FileRelease *next; StrongRef<Node> file; uint64_t offset; uint64_t ppn; bool dirty; };

private:
  FileRelease *file_releases = nullptr;

public:
  void defer(uint64_t ppn, unsigned order = 0) { deferred_frees = new DeferredFree{deferred_frees, ppn, order}; }
  void drop(uint64_t ppn) { anonymous_releases = new DeferredFree{anonymous_releases, ppn, 0}; }
  DeferredFree *take_anonymous() { auto *r = anonymous_releases; anonymous_releases = nullptr; return r; }
  void release(StrongRef<Node> file, uint64_t offset, uint64_t ppn, bool dirty) { file_releases = new FileRelease{file_releases, file, offset, ppn, dirty}; }
  FileRelease *take_releases() { auto *r = file_releases; file_releases = nullptr; return r; }

  void flush()
  {
    while (deferred_frees)
    {
      auto *p = deferred_frees;
      deferred_frees = p->next;

      physMem.free(PPN{p->ppn}, p->order);

      delete p;
    }
  }
};
} // namespace VMM

static sync<int> munmap_impl(void *addr, std::size_t length,
                             const VMM::VirtualMemoryArea *replacement = nullptr);
static sync<void> split_huge_range(impl::AddressSpace &as, uint64_t start, uint64_t end, bool partial_only);
static void *reserve_area(impl::AddressSpace *as, void *addr, uint64_t frames,
                         int prot, int flags, StrongRef<Node> file, uint64_t offset,
                         StrongRef<VMM::SharedAnonymous> anonymous);
static StrongRef<VMM::SharedAnonymous::Range> coverage(StrongRef<VMM::SharedAnonymous> backing,
                                                     uint64_t offset, uint64_t frames) {
  return backing == nullptr ? StrongRef<VMM::SharedAnonymous::Range>{}
      : StrongRef<VMM::SharedAnonymous::Range>::make(backing, offset, frames);
}

/*
 * The VMA set (see vmm.h). as->memory_areas is the root of an AVL tree keyed
 * by base, or with -DVMA_LIST the head of a list sorted by base.
 *
 * AVL: a binary search tree where, at every node, the two subtrees' heights
 * differ by at most one, so it stays O(log n) deep. Inserting or removing a
 * node can break that by two on the way back up; a rotation (or two) at that
 * node fixes it without changing the in-order (base) order.
 *
 * Each node also keeps max_free, the longest free hole in its subtree, so
 * find_free can skip subtrees with nothing big enough. It depends on the
 * subtree's free and length fields: anything that changes them must call
 * fix() (vma_set_free does). height and max_free are recomputed by update()
 * at every node a rotation, insert or remove touches.
 *
 * The functions here are recursive, at most the tree's height deep: ~25 for
 * 100k VMAs, fine on a kernel stack.
 */
using VMM::VirtualMemoryArea;

#ifdef VMA_LIST

static void fix(impl::AddressSpace *, VirtualMemoryArea *) {}

// node goes right after area
static void link_after(impl::AddressSpace *, VirtualMemoryArea *area, VirtualMemoryArea *node) {
  node->next = area->next;
  area->next = node;
}

// takes area's successor out and returns it
static VirtualMemoryArea *unlink_next(impl::AddressSpace *, VirtualMemoryArea *area) {
  VirtualMemoryArea *next = area->next;
  area->next = next->next;
  return next;
}

VirtualMemoryArea *VMM::vma_find(impl::AddressSpace *as, uint64_t vpn) {
  VirtualMemoryArea *area = as->memory_areas;
  while (area->next != nullptr && area->next->base <= vpn)
    area = area->next;
  return area;
}

VirtualMemoryArea *VMM::vma_first(impl::AddressSpace *as) { return as->memory_areas; }

VirtualMemoryArea *VMM::vma_next(impl::AddressSpace *, VirtualMemoryArea *area) {
  return area->next;
}

uint64_t VMM::find_free(impl::AddressSpace *as, uint64_t frames, uint64_t hint, uint64_t alignment) {
  for (VirtualMemoryArea *area = vma_find(as, hint); area; area = area->next) {
    uint64_t base = area->base < hint ? hint : area->base;
    base = (base + alignment - 1) & ~(alignment - 1);
    if (area->free && base < area->base + area->length &&
        area->base + area->length - base >= frames) return base;
  }
  return 0;
}

void VMM::vma_clear(impl::AddressSpace *as) {
  for (VirtualMemoryArea *a = as->memory_areas; a;) {
    VirtualMemoryArea *next = a->next;
    delete a;
    a = next;
  }
  as->memory_areas = nullptr;
}

void VMM::vma_clone(impl::AddressSpace *dst, impl::AddressSpace *src) {
  vma_clear(dst);
  VirtualMemoryArea **link = &dst->memory_areas;
  for (VirtualMemoryArea *a = src->memory_areas; a; a = a->next)
  {
    *link = new VirtualMemoryArea{nullptr, a->free, a->base, a->length, a->prot, a->flags, a->file, a->offset, a->anonymous, a->coverage};
    link = &(*link)->next;
  }
}

#else // the AVL tree

static int height(VirtualMemoryArea *n) { return n ? n->height : 0; }
static uint64_t max_free(VirtualMemoryArea *n) { return n ? n->max_free : 0; }
static uint64_t max(uint64_t a, uint64_t b) { return a < b ? b : a; }

// recomputes n's height and max_free from its children's
static void update(VirtualMemoryArea *n) {
  n->height = 1 + int(max(height(n->left), height(n->right)));
  n->max_free = max(n->free ? n->length : 0, max(max_free(n->left), max_free(n->right)));
}

/*
 *      n          l
 *     / \        / \
 *    l   c  ->  a   n
 *   / \            / \
 *  a   b          b   c
 */
static VirtualMemoryArea *rotate_right(VirtualMemoryArea *n) {
  VirtualMemoryArea *l = n->left;
  n->left = l->right;
  l->right = n;
  update(n);
  update(l);
  return l;
}

static VirtualMemoryArea *rotate_left(VirtualMemoryArea *n) {
  VirtualMemoryArea *r = n->right;
  n->right = r->left;
  r->left = n;
  update(n);
  update(r);
  return r;
}

// n's children are balanced and up to date; returns the subtree's new root
static VirtualMemoryArea *rebalance(VirtualMemoryArea *n) {
  update(n);
  int balance = height(n->left) - height(n->right);
  if (balance > 1) {
    // left-right: first turn it into left-left
    if (height(n->left->left) < height(n->left->right)) n->left = rotate_left(n->left);
    return rotate_right(n);
  }
  if (balance < -1) {
    if (height(n->right->right) < height(n->right->left)) n->right = rotate_right(n->right);
    return rotate_left(n);
  }
  return n;
}

static VirtualMemoryArea *tree_insert(VirtualMemoryArea *n, VirtualMemoryArea *node) {
  if (n == nullptr) {
    node->left = node->right = nullptr;
    update(node);
    return node;
  }
  if (node->base < n->base) n->left = tree_insert(n->left, node);
  else n->right = tree_insert(n->right, node);
  return rebalance(n);
}

// takes the lowest node out of n's subtree into *min
static VirtualMemoryArea *tree_remove_min(VirtualMemoryArea *n, VirtualMemoryArea **min) {
  if (n->left == nullptr) {
    *min = n;
    return n->right;
  }
  n->left = tree_remove_min(n->left, min);
  return rebalance(n);
}

// Takes the node at base out (it isn't deleted). Nodes are relinked, never
// copied into each other: callers hold pointers to them.
static VirtualMemoryArea *tree_remove(VirtualMemoryArea *n, uint64_t base) {
  ASSERT(n != nullptr);
  if (base < n->base) n->left = tree_remove(n->left, base);
  else if (base > n->base) n->right = tree_remove(n->right, base);
  else {
    if (n->left == nullptr) return n->right;
    if (n->right == nullptr) return n->left;
    // two children: its successor (the lowest on its right) takes its place
    VirtualMemoryArea *min;
    VirtualMemoryArea *right = tree_remove_min(n->right, &min);
    min->left = n->left;
    min->right = right;
    n = min;
  }
  return rebalance(n);
}

// after base's free or length changed: update it and everything above it
static void tree_fix(VirtualMemoryArea *n, uint64_t base) {
  if (n->base != base) tree_fix(base < n->base ? n->left : n->right, base);
  update(n);
}

static void fix(impl::AddressSpace *as, VirtualMemoryArea *area) {
  tree_fix(as->memory_areas, area->base);
}

// The insert passes through area (node's base is between area's and its
// successor's), so it also updates area, which the caller may have shrunk.
static void link_after(impl::AddressSpace *as, VirtualMemoryArea *, VirtualMemoryArea *node) {
  as->memory_areas = tree_insert(as->memory_areas, node);
}

static VirtualMemoryArea *unlink_next(impl::AddressSpace *as, VirtualMemoryArea *area) {
  VirtualMemoryArea *next = VMM::vma_next(as, area);
  as->memory_areas = tree_remove(as->memory_areas, next->base);
  return next;
}

static uint64_t tree_find_free(VirtualMemoryArea *n, uint64_t frames, uint64_t hint, uint64_t alignment) {
  if (n == nullptr || n->max_free < frames) return 0;
  // if n ends at or before hint, so does all of its left
  if (n->base + n->length > hint) {
    if (uint64_t base = tree_find_free(n->left, frames, hint, alignment)) return base;
    uint64_t base = (max(n->base, hint) + alignment - 1) & ~(alignment - 1);
    if (n->free && base < n->base + n->length && n->base + n->length - base >= frames) return base;
  }
  return tree_find_free(n->right, frames, hint, alignment);
}

static void tree_delete(VirtualMemoryArea *n) {
  if (n == nullptr) return;
  tree_delete(n->left);
  tree_delete(n->right);
  delete n;
}

static VirtualMemoryArea *tree_copy(VirtualMemoryArea *a) {
  if (a == nullptr) return nullptr;
  auto *c = new VirtualMemoryArea{nullptr, a->free, a->base, a->length, a->prot, a->flags, a->file, a->offset, a->anonymous, a->coverage};
  c->left = tree_copy(a->left);
  c->right = tree_copy(a->right);
  c->height = a->height;
  c->max_free = a->max_free;
  return c;
}

VirtualMemoryArea *VMM::vma_find(impl::AddressSpace *as, uint64_t vpn) {
  VirtualMemoryArea *best = nullptr;
  for (VirtualMemoryArea *n = as->memory_areas; n;) {
    if (n->base <= vpn) { best = n; n = n->right; }
    else n = n->left;
  }
  return best ? best : vma_first(as);
}

VirtualMemoryArea *VMM::vma_first(impl::AddressSpace *as) {
  VirtualMemoryArea *n = as->memory_areas;
  while (n && n->left) n = n->left;
  return n;
}

// the lowest base above area's: no parent pointers, so search from the root
VirtualMemoryArea *VMM::vma_next(impl::AddressSpace *as, VirtualMemoryArea *area) {
  VirtualMemoryArea *best = nullptr;
  for (VirtualMemoryArea *n = as->memory_areas; n;) {
    if (n->base > area->base) { best = n; n = n->left; }
    else n = n->right;
  }
  return best;
}

uint64_t VMM::find_free(impl::AddressSpace *as, uint64_t frames, uint64_t hint, uint64_t alignment) {
  return tree_find_free(as->memory_areas, frames, hint, alignment);
}

void VMM::vma_clear(impl::AddressSpace *as) {
  tree_delete(as->memory_areas);
  as->memory_areas = nullptr;
}

void VMM::vma_clone(impl::AddressSpace *dst, impl::AddressSpace *src) {
  vma_clear(dst);
  dst->memory_areas = tree_copy(src->memory_areas);
}

#endif // VMA_LIST

bool VMM::vma_alive(impl::AddressSpace *as) { return as->memory_areas != nullptr; }

bool VMM::range_is_free(impl::AddressSpace *as, uint64_t base, uint64_t frames) {
  VirtualMemoryArea *area = vma_find(as, base);
  return area->free && base >= area->base && area->length - (base - area->base) >= frames;
}

VirtualMemoryArea *VMM::carve(impl::AddressSpace *as, uint64_t base, uint64_t frames) {
  ASSERT(range_is_free(as, base, frames));
  VirtualMemoryArea *area = vma_split(as, base);
  vma_split(as, base + frames);
  return area;
}

VirtualMemoryArea *VMM::vma_split(impl::AddressSpace *as, uint64_t vpn) {
  if (vpn < VA_START.vpn().vpn() || vpn >= (VA_END >> LOG_FRAME_SIZE)) return nullptr;
  VirtualMemoryArea *area = vma_find(as, vpn);
  if (area->base == vpn) return area;

  uint64_t before = vpn - area->base;
  uint64_t offset = area->free ? 0 : area->offset + before * FRAME_SIZE;
  // The second half's coverage exists before the first half's shrinks: a
  // shared anonymous page is freed the moment no Range covers it.
  auto *rest = new VirtualMemoryArea{
    nullptr, area->free, vpn, area->length - before, area->prot, area->flags, area->file,
    offset, area->anonymous, coverage(area->anonymous, offset, area->length - before)
  };
  area->length = before;
  area->coverage = coverage(area->anonymous, area->offset, before);
  link_after(as, area, rest);
  return rest;
}

bool VMM::vma_mergeable(const VirtualMemoryArea *a, const VirtualMemoryArea *b) {
  if (a->free || b->free) return a->free && b->free;
  return a->prot == b->prot && a->flags == b->flags && a->file == b->file &&
         a->anonymous == b->anonymous && a->offset + a->length * FRAME_SIZE == b->offset;
}

VirtualMemoryArea *VMM::vma_merge(impl::AddressSpace *as, VirtualMemoryArea *area) {
  if (area->base > VA_START.vpn().vpn()) {
    VirtualMemoryArea *prev = vma_find(as, area->base - 1);
    if (vma_mergeable(prev, area)) area = prev;
  }
  for (VirtualMemoryArea *next; (next = vma_next(as, area)) && vma_mergeable(area, next);) {
    unlink_next(as, area);
    area->length += next->length;
    area->coverage = coverage(area->anonymous, area->offset, area->length);
    delete next;
    fix(as, area);
  }
  return area;
}

void VMM::vma_set_free(impl::AddressSpace *as, VirtualMemoryArea *area, bool free) {
  area->free = free;
  fix(as, area);
}

void VMM::vma_init(impl::AddressSpace *as) {
  ASSERT(as->memory_areas == nullptr);
  as->memory_areas = impl::AddressSpace::initial_areas();
}

#ifdef VMA_CHECK
namespace {
struct CheckState { uint64_t expect = VMM::VA_START.vpn().vpn(); bool prev_free = false; };

// the next VMA in base order
void check_one(VirtualMemoryArea *a, CheckState &s) {
  using namespace VMM;
  if (a->base != s.expect || a->length == 0 || a->length > (VA_END >> LOG_FRAME_SIZE) - a->base)
    KPANIC("vma_check: VMA at ? (? pages), expected base ?\n", a->base, Dec(a->length), s.expect);
  if (a->free && s.prev_free) KPANIC("vma_check: two free holes meet at ?\n", a->base);
  if (a->free && (a->file != nullptr || a->anonymous != nullptr || a->coverage != nullptr))
    KPANIC("vma_check: free hole at ? still holds a file or backing\n", a->base);
  s.prev_free = a->free;
  s.expect = a->base + a->length;
}

#ifndef VMA_LIST
// In order, by hand (vma_next assumes the order is right). Bases in strict
// order everywhere is exactly "a search tree", so check_one checks that too.
void check_tree(VirtualMemoryArea *n, CheckState &s) {
  if (n == nullptr) return;
  check_tree(n->left, s);
  check_one(n, s);
  check_tree(n->right, s);
  int balance = height(n->left) - height(n->right);
  int h = n->height;
  uint64_t mf = n->max_free;
  update(n);
  if (n->height != h || n->max_free != mf || balance < -1 || balance > 1)
    KPANIC("vma_check: node at ?: height ? (should be ?), max_free ? (should be ?), balance ?\n",
           n->base, Dec(h), Dec(n->height), Dec(mf), Dec(n->max_free), balance);
}
#endif
} // namespace
#endif

void VMM::vma_check([[maybe_unused]] impl::AddressSpace *as) {
#ifdef VMA_CHECK
  if (!vma_alive(as)) return;
  CheckState s;
#ifdef VMA_LIST
  for (VirtualMemoryArea *a = as->memory_areas; a; a = a->next) check_one(a, s);
#else
  check_tree(as->memory_areas, s);
#endif
  if (s.expect != (VA_END >> LOG_FRAME_SIZE)) KPANIC("vma_check: VMAs stop at ?\n", s.expect);
#endif
}

sync<void*> VMM::mmap(void *addr, std::size_t length, int prot, int flags, StrongRef<Node> file, uint64_t offset, bool *collision)
{
  auto *t = impl::CCB::current()->current_thread;
  ASSERT(t != nullptr);
  StrongRef<impl::PCB> process = t->process;

  if (!(bool(flags & MAP_SHARED) ^ bool(flags & MAP_PRIVATE))) co_return MAP_FAILED;
  if ((flags & MAP_HUGE_HINT) && (flags & (MAP_PRIVATE | MAP_ANONYMOUS)) != (MAP_PRIVATE | MAP_ANONYMOUS))
    co_return MAP_FAILED;
  if (file != nullptr && offset % FRAME_SIZE != 0) co_return MAP_FAILED;
  if (bool(flags & MAP_ANONYMOUS) != (file == nullptr)) co_return MAP_FAILED;
  if (length == 0 || length > VA_END - FRAME_SIZE) co_return MAP_FAILED;
  uint64_t frames = (length + FRAME_SIZE - 1)/FRAME_SIZE;
  if (file != nullptr && (offset > INT64_MAX || frames > (INT64_MAX - offset) / FRAME_SIZE))
    co_return MAP_FAILED;
  if (file == nullptr) offset = 0;
  if (addr != nullptr && (!is_canonical((uint64_t)addr) ||
      (uint64_t)addr >= VA_END || length > VA_END - (uint64_t)addr)) co_return MAP_FAILED;
  if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && (addr == nullptr || (uint64_t)addr % FRAME_SIZE != 0)) co_return MAP_FAILED;
  StrongRef<SharedAnonymous> anonymous{};
  if ((flags & MAP_SHARED) && (flags & MAP_ANONYMOUS))
    anonymous = StrongRef<SharedAnonymous>::make();
  if ((flags & MAP_FIXED) && !(flags & MAP_FIXED_NOREPLACE)) {
    VirtualMemoryArea replacement{nullptr, false, uint64_t(addr) >> LOG_FRAME_SIZE,
                                 frames, prot, flags, file, offset, anonymous};
    if (co_await munmap_impl(addr, length, &replacement) != 0) co_return MAP_FAILED;
    co_return addr;
  }

  auto proof = co_await process->as->vma_list_lock;
  if ((flags & MAP_FIXED_NOREPLACE) &&
      !range_is_free(process->as.operator->(), uintptr_t(addr) >> LOG_FRAME_SIZE, frames)) {
    if (collision) *collision = true;
    co_return MAP_FAILED;
  }
  void *result = reserve_area(process->as.operator->(), addr, frames, prot, flags, file, offset, anonymous);
  vma_check(process->as.operator->());
  co_return result;
}

static void *reserve_area(impl::AddressSpace *as, void *addr, uint64_t frames,
                         int prot, int flags, StrongRef<Node> file, uint64_t offset,
                         StrongRef<VMM::SharedAnonymous> anonymous) {
  using namespace VMM;

  bool fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
  uint64_t alignment = (flags & MAP_HUGE_HINT) && !fixed && frames >= HUGE_PAGE_FRAMES ? HUGE_PAGE_FRAMES : 1;
  uint64_t base = 0;
  if (addr != nullptr) {
    uint64_t req = VA(uint64_t(addr)).vpn().vpn();
    req = (req + alignment - 1) & ~(alignment - 1);
    if (range_is_free(as, req, frames)) base = req;
    else if (fixed) return MAP_FAILED;
  }
  if (base == 0) base = find_free(as, frames, VA_START.vpn().vpn(), alignment);
  if (base == 0 && alignment != 1) base = find_free(as, frames, VA_START.vpn().vpn());
  if (base == 0)
  {
    for (VirtualMemoryArea *area = vma_first(as); area; area = vma_next(as, area))
      KPRINT("\t0x?: ? frames (?)\n", area->base, Dec(area->length), area->free ? "free" : "allocated");
    KPRINT("!!! Insufficient memory to allocate ? frames !!!!\n", Dec(frames));
    return MAP_FAILED;
  }

  VirtualMemoryArea *area = carve(as, base, frames);
  vma_set_free(as, area, false);
  area->prot = prot;
  area->flags = flags;
  area->file = file;
  area->offset = offset;
  area->anonymous = anonymous;
  area->coverage = coverage(anonymous, offset, frames);
  return VA(base << LOG_FRAME_SIZE);
}

static SpinLock page_table_lock;

static VMM::PageTableEntry* base_page_table()
{
  return (VMM::PageTableEntry*) VA(PA(get_cr3() & ~(FRAME_SIZE-1))).va();
}

static uint64_t PTE_ppn(VMM::PageTableEntry *layer)
{
  return PA((uint64_t)layer - Sys::hhdm_offset).ppn().ppn();
}
static uint16_t &pte_count(uint64_t ppn) { return VMM::present_ptes[physMem.ppn_index(ppn)]; }
static uint16_t &frame_ref(uint64_t ppn) { return VMM::frame_refs[physMem.ppn_index(ppn)]; }
static bool drop_ref(uint64_t ppn) { LockGuard g(page_table_lock); return --frame_ref(ppn) == 0; }

namespace {
using VMM::PageTableEntry;
constexpr uint64_t PTE_PER_PAGE = FRAME_SIZE / sizeof(PageTableEntry);
static_assert(PTE_PER_PAGE == VMM::HUGE_PAGE_FRAMES);

uint64_t page_index(uint64_t vpn, unsigned level) {
  return (vpn >> (9 * (3 - level))) & (PTE_PER_PAGE - 1);
}

PageTableEntry *page_table(uint64_t ppn) { return VA(PPN{ppn}); }

struct PageLeaf {
  PageTableEntry *entry;
  unsigned order; // For a hole, its page-table level's order.
};

PageLeaf find_leaf_locked(uint64_t vpn, PageTableEntry *table) {
  for (unsigned level = 0; level < 3; ++level) {
    auto *entry = table + page_index(vpn, level);
    unsigned order = 9 * (3 - level);
    if (!entry->present) return {nullptr, order};
    if (entry->large_page) {
      ASSERT(level == 2);
      return {entry, order};
    }
    table = page_table(entry->ppn);
  }
  auto *entry = table + page_index(vpn, 3);
  return {entry->present || entry->retained ? entry : nullptr, 0};
}

PageLeaf find_leaf(VPN vpn, PageTableEntry *root = nullptr) {
  LockGuard guard(page_table_lock);
  return find_leaf_locked(vpn.vpn(), root ? root : base_page_table());
}

uint64_t *entry_bits(PageTableEntry *entry) { return reinterpret_cast<uint64_t *>(entry); }

void publish_entry(PageTableEntry *entry, PageTableEntry value) {
  __atomic_store_n(entry_bits(entry), std::bit_cast<uint64_t>(value), __ATOMIC_RELEASE);
}

PageTableEntry table_entry(uint64_t ppn) {
  return {.present = true, .write = true, .user = true, .ppn = ppn};
}

uint64_t take_split_table(impl::AddressSpace &as, uint64_t vpn) {
  auto **link = &as.huge_mappings;
  while (*link && (*link)->vpn != vpn) link = &(*link)->next;
  ASSERT(*link);
  auto *mapping = *link;
  *link = mapping->next;
  return mapping->table_ppn;
}

bool try_map_huge(impl::AddressSpace &as, uint64_t vpn, int prot) {
  auto *pml4e = reinterpret_cast<PageTableEntry *>(as.cr3) + page_index(vpn, 0);
  PageTableEntry *pdpte;
  bool need_pd;
  {
    LockGuard guard(page_table_lock);
    pdpte = pml4e->present ? page_table(pml4e->ppn) + page_index(vpn, 1) : nullptr;
    need_pd = !pdpte || !pdpte->present;
    if (!need_pd && page_table(pdpte->ppn)[page_index(vpn, 2)].present) return false;
  }

  auto data = physMem.try_alloc(PhysMem::MAX_ORDER);
  if (!data) return false;

  // Reserve a split table at fault time. Partial operations and fork can then
  // split under memory pressure without failing partway through a change.
  unsigned count = 1 + unsigned(!pdpte) + unsigned(need_pd);
  std::optional<PPN> pages[3];
  for (unsigned i = 0; i < count; ++i) {
    pages[i] = physMem.try_alloc();
    if (!pages[i]) {
      while (i) physMem.free(*pages[--i]);
      physMem.free(*data, PhysMem::MAX_ORDER);
      return false;
    }
  }

  LockGuard guard(page_table_lock); // The VMA lock kept this address space stable while allocating.
  if (!pdpte) {
    publish_entry(pml4e, table_entry(pages[2]->ppn()));
    pdpte = page_table(pages[2]->ppn()) + page_index(vpn, 1);
  }
  if (need_pd) {
    publish_entry(pdpte, table_entry(pages[1]->ppn()));
    ++pte_count(pml4e->ppn);
  }
  auto *pd = page_table(pdpte->ppn);
  auto *pde = pd + page_index(vpn, 2);
  auto table_ppn = pages[0]->ppn();
  as.huge_mappings = new (page_table(table_ppn)) VMM::HugeMapping{as.huge_mappings, vpn, table_ppn};
  publish_entry(pde, {.present = true, .write = bool(prot & VMM::PROT_WRITE),
                      .user = true, .large_page = true, .ppn = data->ppn(),
                      .no_execute = !(prot & VMM::PROT_EXEC)});
  ++pte_count(pdpte->ppn);
  impl::invlpg(VA{VPN{vpn}});
  return true;
}
} // namespace

// The caller owns the address-space lock throughout the break-before-make
// sequence. The TLB acknowledgement path does not acquire that lock.
static sync<void> split_huge_page(impl::AddressSpace &as, uint64_t vpn, uint64_t table_ppn) {
  PageTableEntry *pde;
  PageTableEntry old;
  {
    LockGuard guard(page_table_lock);
    auto leaf = find_leaf_locked(vpn, reinterpret_cast<PageTableEntry *>(as.cr3));
    ASSERT(leaf.entry && leaf.order == PhysMem::MAX_ORDER);
    pde = leaf.entry;
    old = std::bit_cast<PageTableEntry>(__atomic_exchange_n(entry_bits(pde), 0, __ATOMIC_SEQ_CST));
  }

  sti();
  co_await TLB::Shootdown{VPN{vpn}, VPN{vpn + VMM::HUGE_PAGE_FRAMES}};

  LockGuard guard(page_table_lock);
  physMem.split_allocation(PPN{old.ppn}, PhysMem::MAX_ORDER);
  auto *table = page_table(table_ppn);
  for (uint64_t i = 0; i < PTE_PER_PAGE; ++i) {
    uint64_t ppn = old.ppn + i;
    frame_ref(ppn) = 1;
    table[i] = {.present = true, .write = old.write, .user = old.user,
                .accessed = old.accessed, .dirty = old.dirty, .ppn = ppn,
                .no_execute = old.no_execute};
  }
  pte_count(table_ppn) = PTE_PER_PAGE;
  publish_entry(pde, table_entry(table_ppn));
}

static sync<void> split_huge_range(impl::AddressSpace &as, uint64_t start, uint64_t end, bool partial_only) {
  for (auto **link = &as.huge_mappings; *link;) {
    auto *mapping = *link;
    uint64_t base = mapping->vpn;
    uint64_t limit = base + VMM::HUGE_PAGE_FRAMES;
    if (start < limit && base < end && (!partial_only || start > base || end < limit)) {
      uint64_t table_ppn = mapping->table_ppn;
      *link = mapping->next;
      co_await split_huge_page(as, base, table_ppn);
    } else {
      link = &mapping->next;
    }
  }
}

VMM::SharedAnonymous::Range::Range(StrongRef<SharedAnonymous> backing, uint64_t offset, uint64_t length)
    : backing(backing), offset(offset), length(length) {
  LockGuard g(backing->lock);
  next = backing->ranges;
  backing->ranges = this;
}

VMM::SharedAnonymous::Range::~Range() {
  LockGuard g(backing->lock);
  auto **r = &backing->ranges;
  while (*r != this) r = &(*r)->next;
  *r = next;
  for (auto **p = &backing->pages; *p;) {
    bool covered = false;
    for (auto *range = backing->ranges; range; range = range->next)
      if ((*p)->offset >= range->offset &&
          ((*p)->offset - range->offset) / FRAME_SIZE < range->length) { covered = true; break; }
    if (covered) { p = &(*p)->next; continue; }
    auto *page = *p;
    *p = page->next;
    if (drop_ref(page->ppn.ppn())) physMem.free(page->ppn);
    delete page;
  }
}

VMM::SharedAnonymous::~SharedAnonymous() {
  while (pages) {
    auto *p = pages;
    pages = p->next;
    if (drop_ref(p->ppn.ppn())) physMem.free(p->ppn);
    delete p;
  }
}


static uint64_t min(uint64_t a, uint64_t b) { return b < a ? b : a; }

static sync<bool> retain_cached_page(StrongRef<Node> file, uint64_t offset, uint64_t ppn, bool dirty = false)
{
  if (file == nullptr) co_return false;
  auto proof = co_await file->mapped_blocks;
  auto cached = proof.data().get(offset);
  if (!cached.has_value() || (*cached)->ppn.ppn() != ppn) co_return false;
  (*cached)->dirty |= dirty;

  if (--(*cached)->refcount == 0)
  {
    // Flush under lock to preserve concurrent writes
    uint64_t size = co_await file->size_in_bytes();
    if ((*cached)->dirty && offset < size &&
        !co_await file->write_uncached(offset, min(FRAME_SIZE, size - offset), (char*)VA(PPN(ppn)).va())) {
      // Retain dirty page when backing store fills
      ++file->orphan_pages;
      file->cache_pin = file;
      co_return true;
    }
    proof.data().remove(offset);
    proof.unlock();
    delete *cached;
    co_return false;
  }
  co_return true;
}

// runs after the page tables stop pointing at the frames, so it can take the cache locks
static sync<void> release_pages(VMM::DeferredFreeList *list)
{
  for (auto *r = list->take_anonymous(); r;) {
    auto *next = r->next;
    if (drop_ref(r->ppn)) list->defer(r->ppn);
    delete r;
    r = next;
  }
  for (auto *r = list->take_releases(); r;)
  {
    auto *next = r->next;
    if (!co_await retain_cached_page(r->file, r->offset, r->ppn, r->dirty)) list->defer(r->ppn);
    delete r;
    r = next;
  }
}

static constexpr uint64_t PTE_PRESENT = 1;
static constexpr uint64_t PTE_WRITE = 1ull << 1;
static constexpr uint64_t PTE_PROT_NONE = 1ull << 9;
static constexpr uint64_t PTE_NX = 1ull << 63;

static uint64_t unmap(impl::AddressSpace &as, VMM::PageTableEntry *layer, uint8_t layer_idx, uint64_t base,
                      uint64_t frames, StrongRef<Node> &file, uint64_t file_offset, VMM::DeferredFreeList* list)
{
  uint64_t mask = (PTE_PER_PAGE-1) << 27;
  uint64_t index = (base & mask) >> 27;

  if (layer_idx == 3)
  {
    uint64_t to_delete = min(frames, PTE_PER_PAGE-index);

    uint64_t removed = 0;
    for (uint64_t i = index; i < index+to_delete; i++)
    {
      // Hardware updates A/D bits concurrently even under the software lock.
      uint64_t old = __atomic_exchange_n((uint64_t*)(void*)(layer+i), 0, __ATOMIC_SEQ_CST);
      if (old & PTE_PROT_NONE)
        old |= PTE_PRESENT;
      if (!(old & 1)) continue;
      uint64_t ppn = (old >> LOG_FRAME_SIZE) & ((uint64_t(1) << 36) - 1);
      uint64_t page_off = file_offset + (i - index) * FRAME_SIZE;
      if (file == nullptr)
      {
        list->drop(ppn);
      }
      else list->release(file, page_off, ppn, old & (1 << 6));
      removed++;
    }

    ASSERT(pte_count(PTE_ppn(layer)) >= removed);
    pte_count(PTE_ppn(layer)) -= removed;

    return to_delete;
  }

  uint64_t covered = 0;
  while (covered < frames && index < PTE_PER_PAGE)
  {
    VMM::PageTableEntry *entry = layer + index;
    uint64_t pages_per_pte = 1l << (9 * (3 - layer_idx));
    uint64_t offset_in_entry = (base >> (9 * layer_idx)) & (pages_per_pte - 1);
    uint64_t want = min(frames - covered, pages_per_pte - offset_in_entry);

    if (!entry->present)
    {
      // Subtree was never mapped; skip only the rest of this entry.
      covered += want;
      base += want << (9 * layer_idx);
      index = (base & mask) >> 27;
      continue;
    }

    if (layer_idx == 2 && entry->large_page) {
      ASSERT(file == nullptr && want == VMM::HUGE_PAGE_FRAMES && offset_in_entry == 0);
      auto old = std::bit_cast<PageTableEntry>(__atomic_exchange_n(entry_bits(entry), 0, __ATOMIC_SEQ_CST));
      list->defer(old.ppn, PhysMem::MAX_ORDER);
      list->defer(take_split_table(as, base >> (9 * layer_idx)));
      --pte_count(PTE_ppn(layer));
      covered += want;
      base += want << (9 * layer_idx);
      index = (base & mask) >> 27;
      continue;
    }

    uint64_t to_free = unmap(as, (VMM::PageTableEntry *)VA(PPN(entry->ppn)).va(), layer_idx + 1,
                             base << 9, want, file, file_offset + covered * FRAME_SIZE, list);
    if (pte_count(entry->ppn) == 0)
    {
      entry->present = false;
      list->defer(entry->ppn);
      if (layer_idx != 0) pte_count(PTE_ppn(layer))--;
    }

    covered += to_free;
    base += to_free << (9 * layer_idx);
    index = (base & mask) >> 27;
  }

  return covered;
}

static void unmap(impl::AddressSpace &as, VPN base, uint64_t frames, StrongRef<Node> file,
                  uint64_t offset, VMM::DeferredFreeList* list)
{
  LockGuard g(page_table_lock);
  unmap(as, reinterpret_cast<PageTableEntry *>(as.cr3), 0, base.vpn(), frames, file, offset, list);
}

static sync<void> write_back(VPN base, uint64_t frames, StrongRef<Node> file, uint64_t offset,
                             VMM::PageTableEntry *root = nullptr);

static sync<int> munmap_impl(void *addr, std::size_t length,
                             const VMM::VirtualMemoryArea *replacement)
{
  using namespace VMM;
  auto *t = impl::CCB::current()->current_thread;
  ASSERT(t != nullptr);
  StrongRef<impl::PCB> process = t->process;

  if (!is_canonical((uint64_t)addr) || (uint64_t)addr % FRAME_SIZE != 0)
  {
    KPRINT("!!! Misaligned munmap !!!\n");
    co_return -1;
  }

  uint64_t base = VA((uint64_t)addr).vpn().vpn();
  uint64_t frames = (length + FRAME_SIZE - 1)/FRAME_SIZE;
  if (frames == 0)
  {
    KPRINT("!!! munmap len 0 !!!\n");
    co_return -1;
  }
  if (base == 0)
  {
    base = 1; // if we're starting at addr 0, we may as well just start at 1!
    frames -= 1; // already "freed" the first page
    if (frames == 0) co_return 0; // was only trying to free the null page apparently
  }
  // Refuse before changing anything: failing halfway would leave VMAs free
  // whose pages are still mapped.
  if (base >= (VA_END >> LOG_FRAME_SIZE) || frames > (VA_END >> LOG_FRAME_SIZE) - base)
  {
    KPRINT("!!! Attempted to free beyond end of memory !!!\n");
    co_return -1;
  }
  uint64_t o_base = base;
  uint64_t o_frames = frames;

  auto proof = co_await process->as->vma_list_lock;

  impl::AddressSpace *as = process->as.operator->();
  co_await split_huge_range(*as, o_base, o_base + o_frames, true);

  VirtualMemoryArea *area = vma_find(as, base);

  // when munmapping VMA, keep data to pass to PTE logic
  struct UnmapRange {
    UnmapRange *next;
    uint64_t base;   // VA
    uint64_t length; // pages
    StrongRef<Node> file;
    uint64_t offset;
    int flags;
  };
  UnmapRange *actually_freed = nullptr;

  while (!(area->free && area->base+area->length >= base + frames))
  {
    if (area->free) // if already free, we extend past this frame
    {
      frames -= area->length - (base - area->base);
      base = area->base + area->length;
      area = vma_next(as, area);

      if (area == nullptr)
      {
        KPRINT("!!! Attempted to free beyond end of memory !!!\n");
        co_return -1;
      }
      if (area->free) continue; // we assume not free below
    }

    bool contained = area->base+area->length >= base + frames;

    if (base > area->base) area = vma_split(as, base);
    if (contained && area->base+area->length > base + frames) vma_split(as, base + frames);

    actually_freed = new UnmapRange{actually_freed, area->base << LOG_FRAME_SIZE,
                                    area->length, area->file, area->offset, area->flags};
    vma_set_free(as, area, true);
    area->file = nullptr;
    area->coverage = nullptr;
    area->anonymous = nullptr;

    if (!contained)
    {
      frames -= area->length;
      area = vma_next(as, area);

      if (area == nullptr)
      {
        KPRINT("!!! Attempted to free beyond end of memory !!!\n");
        co_return -1;
      }
      base = area->base;
    }
  }

  // Only the holes just made can touch another hole: merge around them.
  for (auto *a = vma_find(as, o_base); a && a->base < o_base + o_frames; a = vma_next(as, a))
    a = vma_merge(as, a);

  for (auto *r = actually_freed; r; r = r->next)
  {
    if (r->file != nullptr && (r->flags & VMM::MAP_SHARED)) co_await write_back(VA(r->base).vpn(), r->length, r->file, r->offset);
  }

  auto *list = new DeferredFreeList();
  for (auto *r = actually_freed; r;)
  {
    auto *next = r->next;
    unmap(*as, VA(r->base).vpn(), r->length, r->file, r->offset, list);
    delete r;
    r = next;
  }
  // Hide replacement hole under VMA lock
  if (replacement) {
    auto *r = replacement;
    ASSERT(reserve_area(as, addr, r->length, r->prot,
                        r->flags, r->file, r->offset, r->anonymous) == addr);
  }
  vma_check(as);
  // drop the VMA lock before sleeping on shootdown so other cores can fault
  proof.unlock();
  // Enable interrupts for mutual shootdown acknowledgments
  sti();
  co_await TLB::Shootdown{VPN{o_base}, VPN{o_base + o_frames}};
  co_await release_pages(list);
  list->flush();
  delete list;

  co_return 0;
}

sync<int> VMM::munmap(void *addr, std::size_t length) {
  co_return co_await munmap_impl(addr, length);
}

static VMM::PageTableEntry *find_entry(VPN vpn, VMM::PageTableEntry *root = nullptr) {
  return find_leaf(vpn, root).entry;
}

bool VMM::page_present(impl::AddressSpace *as, uint64_t vpn) {
  return find_entry(VPN{vpn}, (VMM::PageTableEntry*)as->cr3) != nullptr;
}

static void update_prot(VMM::PageTableEntry *entry, int prot, bool shared, bool exclusive_huge = false) {
  LockGuard lock(page_table_lock);
  auto *word = (uint64_t*)(void*)entry;
  uint64_t old = __atomic_load_n(word, __ATOMIC_RELAXED);
  bool saved = false;
  while (!saved) {
    uint64_t updated = old & ~(PTE_PRESENT | PTE_WRITE | PTE_PROT_NONE | PTE_NX);
    updated |= prot == VMM::PROT_NONE ? PTE_PROT_NONE : PTE_PRESENT;
    if (!(prot & VMM::PROT_EXEC))
      updated |= PTE_NX;
    bool wants_write = (prot & VMM::PROT_WRITE) != 0;
    bool was_writable = (old & PTE_WRITE) != 0;

    if (wants_write) {
      if (shared || was_writable || exclusive_huge)
        updated |= PTE_WRITE;
    }
    saved = __atomic_compare_exchange_n(word, &old, updated, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
  }
}

sync<int> VMM::mprotect(uintptr_t addr, std::size_t length, int prot) {
  if (addr < VA_START.va() || addr >= VA_END || length > VA_END - addr)
    co_return Syscall::ENOMEM;
  if (prot & (PROT_WRITE | PROT_EXEC))
    prot |= PROT_READ;

  uint64_t first = addr / FRAME_SIZE;
  uint64_t end = first + (length + FRAME_SIZE - 1) / FRAME_SIZE;
  auto as = impl::CCB::current()->current_thread->process->as;
  auto guard = co_await as->vma_list_lock;
  if (!vma_alive(as.operator->()))
    co_return Syscall::ENOMEM;
  auto *first_area = vma_find(as.operator->(), first);
  auto *area = first_area;
  while (area && area->base < end) {
    if (area->free)
      co_return Syscall::ENOMEM;
    if ((prot & PROT_WRITE) && (area->flags & VMA_DENY_WRITE))
      co_return Syscall::EACCES;
    area = vma_next(as.operator->(), area);
  }

  co_await split_huge_range(*as.operator->(), first, end, prot != PROT_NONE);
  area = first_area;
  while (area && area->base < end) {
    if (area->prot != prot) {
      if (first > area->base)
        area = vma_split(as.operator->(), first);
      if (end < area->base + area->length)
        vma_split(as.operator->(), end);
      area->prot = prot;
      for (uint64_t vpn = area->base; vpn < area->base + area->length;) {
        auto leaf = find_leaf(VPN{vpn}, reinterpret_cast<PageTableEntry *>(as->cr3));
        if (leaf.entry) update_prot(leaf.entry, prot, area->flags & MAP_SHARED, leaf.order != 0);
        uint64_t span = uint64_t{1} << leaf.order;
        vpn = (vpn & ~(span - 1)) + span;
      }
    }
    area = vma_next(as.operator->(), area);
  }

  for (area = vma_find(as.operator->(), first); area && area->base < end;
       area = vma_next(as.operator->(), area)) {
    area = vma_merge(as.operator->(), area);
  }
  vma_check(as.operator->());

  guard.unlock();
  sti();
  co_await TLB::Shootdown{VPN{first}, VPN{end}};
  co_return 0;
}

VMM::MappingInfo VMM::lookup_mapping(uintptr_t addr) {
  LockGuard guard(page_table_lock);
  auto leaf = find_leaf_locked(addr >> LOG_FRAME_SIZE, base_page_table());
  if (!leaf.entry) return {};
  uint64_t size = FRAME_SIZE << leaf.order;
  return {(leaf.entry->ppn << LOG_FRAME_SIZE) + (addr & (size - 1)), size};
}

uint64_t VMM::physical_address(uintptr_t addr) {
  return lookup_mapping(addr).physical;
}

sync<int> VMM::madvise(uintptr_t addr, std::size_t length, int advice) {
  if (addr % FRAME_SIZE || advice != MADV_DONTNEED) co_return Syscall::EINVAL;
  if (length == 0) co_return 0;
  uint64_t start = addr >> LOG_FRAME_SIZE;
  uint64_t frames = (length + FRAME_SIZE - 1) / FRAME_SIZE;
  auto as = impl::CCB::current()->current_thread->process->as;
  auto *space = as.operator->();
  auto proof = co_await as->vma_list_lock;
  if (!vma_alive(space)) co_return Syscall::ENOMEM;
  for (auto *area = vma_find(space, start); area && area->base < start + frames; area = vma_next(space, area)) {
    if (area->free) co_return Syscall::ENOMEM;
    if ((area->flags & (MAP_PRIVATE | MAP_ANONYMOUS)) != (MAP_PRIVATE | MAP_ANONYMOUS))
      co_return Syscall::EINVAL;
  }
  co_await split_huge_range(*space, start, start + frames, true);
  DeferredFreeList list;
  unmap(*space, VPN{start}, frames, {}, 0, &list);
  proof.unlock();
  sti();
  co_await TLB::Shootdown{VPN{start}, VPN{start + frames}};
  co_await release_pages(&list);
  list.flush();
  co_return 0;
}

sync<uintptr_t> VMM::brk(uintptr_t requested) {
  auto as = impl::CCB::current()->current_thread->process->as;
  auto guard = co_await as->heap_lock;
  if (!as->heap_start || requested < as->heap_start || requested >= VA_END)
    co_return as->heap_break;
  uintptr_t old_end = (as->heap_break + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
  uintptr_t new_end = (requested + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
  if (new_end > old_end) {
    void *result = co_await mmap((void*)old_end, new_end - old_end, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, {}, 0);
    if (result == MAP_FAILED) co_return as->heap_break;
  } else if (new_end < old_end && co_await munmap((void*)new_end, old_end - new_end)) {
    co_return as->heap_break;
  }
  as->heap_break = requested;
  co_return requested;
}

sync<int> VMM::mincore(uintptr_t addr, size_t length, unsigned char *vec) {
  if (addr % FRAME_SIZE) co_return Syscall::EINVAL;
  if (addr < FRAME_SIZE || addr >= VA_END || length > VA_END - addr) co_return Syscall::ENOMEM;
  size_t pages = (length + FRAME_SIZE - 1) / FRAME_SIZE;
  if (pages && (uintptr_t(vec) < FRAME_SIZE || uintptr_t(vec) > VA_END - pages))
    co_return Syscall::EFAULT;
  auto as = impl::CCB::current()->current_thread->process->as;
  unsigned char result[64];
  for (size_t i = 0; i < pages;) {
    size_t n = pages - i < sizeof(result) ? pages - i : sizeof(result);
    {
      auto guard = co_await as->vma_list_lock;
      uint64_t page = addr / FRAME_SIZE + i;
      auto *area = vma_find(as.operator->(), page);
      for (size_t j = 0; j < n; ++j, ++page) {
        if (page == area->base + area->length) area = vma_next(as.operator->(), area);
        if (!area || area->free) co_return Syscall::ENOMEM;
        result[j] = find_entry(VPN{page}, (PageTableEntry*)as->cr3) != nullptr;
        uint64_t offset = area->offset + (page - area->base) * FRAME_SIZE;
        if (!result[j] && area->file != nullptr) {
          auto cache = co_await area->file->mapped_blocks;
          result[j] = cache.data().get(offset).has_value();
        } else if (!result[j] && area->anonymous != nullptr) {
          LockGuard lock(area->anonymous->lock);
          for (auto *p = area->anonymous->pages; p; p = p->next)
            if (p->offset == offset) { result[j] = 1; break; }
        }
      }
    }
    // Copying to a lazy output page may itself fault and acquire the VMA lock.
    if (copy_user_(vec + i, result, n)) co_return Syscall::EFAULT;
    i += n;
  }
  co_return 0;
}

static sync<void> write_back(VPN base, uint64_t frames, StrongRef<Node> file, uint64_t offset,
                             VMM::PageTableEntry *root)
{
  for (uint64_t i = 0; i < frames; i++)
  {
    VMM::PageTableEntry *pte = find_entry(VPN{base.vpn() + i}, root);
    if (pte == nullptr) continue;
    uint64_t ppn = pte->ppn;

    uint64_t file_offset = offset + i * FRAME_SIZE;
    auto proof = co_await file->mapped_blocks;
    auto cached = proof.data().get(file_offset);
    bool mine = cached.has_value() && (*cached)->ppn.ppn() == ppn; // private copies aren't the file's page
    if (!mine) continue;
    (*cached)->dirty |= pte->dirty;
    if (!(*cached)->dirty) continue;

    uint64_t size = co_await file->size_in_bytes();
    if (file_offset >= size) continue; // don't expand file...
    co_await file->write_uncached(file_offset, min(FRAME_SIZE, size - file_offset), (char*)VA(PPN(ppn)).va());
  }
}

sync<void> VMM::copy_address_space(StrongRef<impl::AddressSpace> src, StrongRef<impl::AddressSpace> dst)
{
  auto heap_guard = co_await src->heap_lock;
  auto fork_guard = co_await fork_truncate_lock;
  dst->heap_start = src->heap_start;
  dst->heap_break = src->heap_break;
  struct ChildMapping { ChildMapping *next; uint64_t vpn; uint64_t ppn; bool write; bool no_execute; };
  struct ShootRange { ShootRange *next; VPN start; VPN end; };

  struct HiddenPage { HiddenPage *next; VPN vpn; };
  HiddenPage *hidden = nullptr;
  ChildMapping *mappings = nullptr;
  ShootRange *shoots = nullptr;

  auto proof = co_await src->vma_list_lock;
  co_await split_huge_range(*src.operator->(), 0, VA_END >> LOG_FRAME_SIZE, false);

  vma_clone(dst.operator->(), src.operator->());
  vma_check(dst.operator->());

  // the parent's cr3 is active here, so gather what the child needs in one pass
  for (VirtualMemoryArea *a = vma_first(src.operator->()); a; a = vma_next(src.operator->(), a))
  {
    if (a->free) continue;

    bool shared = a->flags & MAP_SHARED;
    bool write = a->prot & PROT_WRITE;
    bool no_execute = !(a->prot & PROT_EXEC);
    bool downgraded = false;

    for (uint64_t i = 0; i < a->length; i++)
    {
      uint64_t vpn = a->base + i;
      VMM::PageTableEntry *pte = find_entry(VPN{vpn});
      if (pte == nullptr) continue;
      if (a->prot == PROT_NONE)
        hidden = new HiddenPage{hidden, VPN{vpn}};
      uint64_t ppn = pte->ppn;

      if (a->file == nullptr)
      {
        // private memory is CoW (the first write on either side copies it); shared memory stays shared
        LockGuard g(page_table_lock);
        ASSERT(frame_ref(ppn) < UINT16_MAX);
        frame_ref(ppn)++;
        if (!shared && pte->write)
        {
          pte->write = false;
          downgraded = true;
        }
        mappings = new ChildMapping{mappings, vpn, ppn, shared && pte->write, no_execute};
        continue;
      }

      // a file page still on its cached frame is shared; the child's first write to a private one copies it
      auto cache = co_await a->file->mapped_blocks;
      auto cached = cache.data().get(a->offset + i * FRAME_SIZE);
      if (cached.has_value() && (*cached)->ppn.ppn() == ppn)
      {
        (*cached)->refcount++;
        mappings = new ChildMapping{mappings, vpn, ppn, shared && write, no_execute};
        continue;
      }

      uint64_t child_ppn = physMem.alloc().ppn();
      memcpy((char*)VA(PPN(child_ppn)).va(), (char*)VA(PPN(ppn)).va(), FRAME_SIZE);
      mappings = new ChildMapping{mappings, vpn, child_ppn, write, no_execute};
    }

    if (downgraded) shoots = new ShootRange{shoots, VPN{a->base}, VPN{a->base + a->length}};
  }

  uint64_t parent_cr3 = get_cr3();
  set_cr3(dst->cr3_phys());
  for (ChildMapping *m = mappings; m;)
  {
    impl::map(VPN{m->vpn}, PPN{m->ppn}, true, m->write, m->no_execute);
    ChildMapping *next = m->next;
    delete m;
    m = next;
  }
  while (hidden) {
    auto *page = hidden;
    hidden = page->next;
    update_prot(find_entry(page->vpn), PROT_NONE, false);
    delete page;
  }
  set_cr3(parent_cr3);

  // drop the VMA lock before the shootdown, same as munmap
  proof.unlock();
  sti();
  for (ShootRange *s = shoots; s;)
  {
    co_await TLB::Shootdown{s->start, s->end};
    ShootRange *next = s->next;
    delete s;
    s = next;
  }
}

sync<void> VMM::truncate_file(StrongRef<Node> file, uint32_t length) {
  auto writer = co_await file->write_lock;
  LockedAddressSpaces spaces;
  // VMA before page cache, exclude faults through shootdown
  co_await spaces.lock();
  auto cache = co_await file->mapped_blocks;
  uint64_t old_size = co_await file->size_in_bytes();
  if (length > old_size && old_size % FRAME_SIZE) {
    uint64_t tail = old_size % FRAME_SIZE;
    auto page = cache.data().get(old_size - tail);
    if (page.has_value()) memset((char *)VA((*page)->ppn).va() + tail, 0, FRAME_SIZE - tail);
  }
  co_await file->truncate(length);
  if (length < old_size) {
    auto *list = new DeferredFreeList();
    uint64_t first_removed = (uint64_t(length) + FRAME_SIZE - 1) / FRAME_SIZE;
    for (auto *s = spaces.head; s; s = s->next) {
      // reset() leaves no VMAs before destroy() frees the page-table root.
      auto *root = (PageTableEntry*)s->as->cr3;
      for (auto *a = vma_first(s->as.operator->()); a; a = vma_next(s->as.operator->(), a)) {
        if (a->free || a->file != file) continue;
        uint64_t start = a->offset / FRAME_SIZE;
        uint64_t skip = first_removed > start ? min(a->length, first_removed - start) : 0;
        if (skip < a->length) {
          LockGuard g(page_table_lock);
          unmap(*s->as.operator->(), root, 0, a->base + skip, a->length - skip, file,
                a->offset + skip * FRAME_SIZE, list);
        }
        // The surviving last page keeps its prefix (including private COW data).
        if (length % FRAME_SIZE && length / FRAME_SIZE >= start &&
            length / FRAME_SIZE - start < a->length) {
          auto *pte = find_entry(VPN{a->base + length / FRAME_SIZE - start}, root);
          if (pte) memset((char*)VA(PPN{pte->ppn}).va() + length % FRAME_SIZE,
                          0, FRAME_SIZE - length % FRAME_SIZE);
        }
      }
    }
    sti();
    co_await TLB::Shootdown{VA_START.vpn(), VPN{VA_END >> LOG_FRAME_SIZE}};
    // Clear pending-release pages before file can regrow
    for (uint64_t offset = uint64_t(length) / FRAME_SIZE * FRAME_SIZE;
         offset < old_size; offset += FRAME_SIZE) {
      auto cached = cache.data().get(offset);
      if (cached.has_value()) {
        uint64_t tail = offset < length ? length - offset : 0;
        memset((char*)VA((*cached)->ppn).va() + tail, 0, FRAME_SIZE - tail);
        if ((*cached)->refcount == 0 && offset >= length) {
          physMem.free((*cached)->ppn);
          delete *cached;
          cache.data().remove(offset);
          if (--file->orphan_pages == 0) file->cache_pin = nullptr;
        }
      }
    }
    cache.unlock();
    co_await release_pages(list);
    list->flush();
    delete list;
  }
}

sync<int64_t> VMM::flush_file(StrongRef<Node> file) {
  LockedAddressSpaces spaces;
  co_await spaces.lock();
  auto cache = co_await file->mapped_blocks;
  for (auto *space = spaces.head; space; space = space->next) {
    auto *root = (PageTableEntry *)space->as->cr3;
    auto *as = space->as.operator->();
    for (auto *area = vma_first(as); area; area = vma_next(as, area)) {
      if (area->free || area->file != file || !(area->flags & MAP_SHARED)) continue;
      for (uint64_t i = 0; i < area->length; i++) {
        auto *pte = find_entry(VPN{area->base + i}, root);
        if (pte == nullptr || !pte->dirty) continue;
        auto page = cache.data().get(area->offset + i * FRAME_SIZE);
        if (page.has_value() && (*page)->ppn.ppn() == pte->ppn) (*page)->dirty = true;
      }
    }
  }

  struct DirtyPage {
    DirtyPage *next;
    uint64_t offset;
    Node::FileMapping *page;
  };
  DirtyPage *dirty = nullptr;
  cache.data().for_each([&](uint64_t offset, Node::FileMapping *page) {
    if (page->dirty) dirty = new DirtyPage{dirty, offset, page};
  });

  uint64_t size = co_await file->size_in_bytes();
  int64_t result = 0;
  while (dirty) {
    auto *entry = dirty;
    dirty = entry->next;
    auto *page = entry->page;
    bool written = true;
    if (entry->offset < size) {
      written = co_await file->write_uncached(entry->offset, min(FRAME_SIZE, size - entry->offset),
        (const char *)VA(page->ppn).va());
    }
    if (!written) {
      result = Syscall::ENOSPC;
    } else {
      page->dirty = false;
      if (page->refcount == 0) {
        cache.data().remove(entry->offset);
        physMem.free(page->ppn);
        delete page;
        if (--file->orphan_pages == 0) file->cache_pin = nullptr;
      }
    }
    delete entry;
  }
  co_return result;
}

void impl::map(VPN vpn, PPN ppn, bool user, bool write, bool no_execute,
               uint64_t root, bool uncached)
{
  LockGuard g(page_table_lock);
  auto* layer = root ? (VMM::PageTableEntry*)root : base_page_table();

  uint64_t mask = (PTE_PER_PAGE - 1) << 27;
  uint64_t index = vpn.vpn();

  for (int i = 0; i < 3; i++)
  {
    VMM::PageTableEntry *entry = layer + ((index & mask) >> 27);
    if (!entry->present)
    {
      // physMem.alloc zeros the frame
      *entry = { .present = true, .write = true, .user = true, .ppn = physMem.alloc().ppn(), .no_execute = false };
      if (i != 0) pte_count(PTE_ppn(layer))++;
    }

    ASSERT(!entry->large_page);
    layer = (VMM::PageTableEntry*) VA(PPN(entry->ppn)).va();
    index <<= 9;
  }

  VMM::PageTableEntry *entry = layer + ((index & mask) >> 27);
  ASSERT(!entry->present);

  *entry = {
    .present = true,
    .write = write,
    .user = user,
    .write_through = uncached,
    .cache_disable = uncached,
    .ppn = ppn.ppn(),
    .no_execute = no_execute
  };
  pte_count(PTE_ppn(layer))++;
  invlpg((void *)VA{vpn}.va());
}

struct FaultTableEntry
{
  int refs = 0; // 0 => free; owner + waiters hold refs (no heap)
  uint64_t vpn = 0;
  uint64_t cr3 = 0; // address space; VPN alone is not unique
  Future<bool> done{};
};
constexpr uint8_t FAULT_TABLE_SIZE = 32;
SpinLock fault_table_lock;
FaultTableEntry fault_table[FAULT_TABLE_SIZE];

// VA goes in cr2
static sync<void> pageFault(uintptr_t cr2, impl::PageFaultTrapFrame *trap_frame,
                            Atomic<bool>& done, int& signal, int& code)
{
  struct Completion { Atomic<bool> &done; ~Completion() { done.set(true); } } completion{done};
  bool is_write_fault = trap_frame->error_code & 0b10;

  VPN vpn = VA(cr2).vpn();

  ASSERT(impl::CCB::current()->current_thread != nullptr);

  auto as = impl::CCB::current()->current_thread->process->as;
  auto *root = (VMM::PageTableEntry*)as->cr3;

  auto vma_lock = co_await as->vma_list_lock;

  VMM::VirtualMemoryArea *area = VMM::vma_alive(as.operator->()) && cr2 >= VMM::VA_START.va() && cr2 < VMM::VA_END
      ? VMM::vma_find(as.operator->(), vpn.vpn()) : nullptr;
  if (!area || area->free || vpn.vpn() < area->base || vpn.vpn() >= area->base + area->length)
  {
    signal = 11; code = 1;
    co_return;
  }
  int permission = (trap_frame->error_code & 16) ? VMM::PROT_EXEC :
                   is_write_fault ? VMM::PROT_WRITE : VMM::PROT_READ;
  if (!(area->prot & permission)) {
    signal = 11; code = 2;
    co_return;
  }
  {
    auto *process = impl::CCB::current()->current_thread->process.operator->();
    LockGuard g{process->limit_lock};
    if ((area->flags & VMM::MAP_KERNEL_STACK) && cr2 >= process->main_stack_base && cr2 < process->main_stack_top &&
        !VMM::physical_address(cr2)) {
      uint64_t allowed = (process->stack_soft + FRAME_SIZE - 1) & ~(FRAME_SIZE - 1);
      if (cr2 < process->main_stack_top - allowed) {
        signal = 11; code = 1;
        co_return;
      }
    }
  }
  bool is_private = area->flags & VMM::MAP_PRIVATE;
  bool priv = is_private && is_write_fault; // are we making a new private mapping and already triggering CoW
  uint64_t offset = area->offset + (vpn.vpn() - area->base) * FRAME_SIZE;
  if (area->file != nullptr && offset >= co_await area->file->size_in_bytes()) {
    signal = 7; code = 2;
    co_return;
  }

  auto leaf = find_leaf(vpn, root);
  if (leaf.entry && leaf.order != 0) {
    impl::invlpg(VA{vpn});
    co_return;
  }
  uint64_t huge_base = vpn.vpn() & ~(VMM::HUGE_PAGE_FRAMES - 1);
  if (!leaf.entry && (area->flags & VMM::MAP_HUGE_HINT) && huge_base >= area->base &&
      huge_base + VMM::HUGE_PAGE_FRAMES <= area->base + area->length &&
      try_map_huge(*as.operator->(), huge_base, area->prot)) co_return;

  fault_table_lock.lock();
  int8_t first_free = -1;
  for (int8_t i = 0; i < FAULT_TABLE_SIZE; i++)
  {
    if (first_free == -1 && fault_table[i].refs == 0) first_free = i;

    if (fault_table[i].refs > 0 && fault_table[i].vpn == vpn.vpn() &&
        fault_table[i].cr3 == as->cr3_phys())
    {
      fault_table[i].refs++;
      fault_table_lock.unlock();
      vma_lock.unlock();
      co_await fault_table[i].done;
      fault_table_lock.lock();
      fault_table[i].refs--;
      fault_table_lock.unlock();
      co_return;
    }
  }
  if (auto *pte = leaf.entry; pte)
  {
    fault_table_lock.unlock();

    if (priv) // private write to a page that was mapped read-only
    {
      if (!(area->prot & VMM::PROT_WRITE))
      {
        KPANIC("Write fault: ? (page ?) (in area ?, len ? [?])\n", cr2, vpn.vpn(), area->base, area->length, area->free ? "free" : "alloc");
      }

      uint64_t oldPpn = 0;
      uint64_t newPpn = 0;
      bool did_cow = false;
      StrongRef<Node> cow_file = area->file;
      if (area->file == nullptr)
      {
        LockGuard g(page_table_lock);
        if (!pte->write)
        {
          oldPpn = pte->ppn;
          if (frame_ref(oldPpn) > 1)
          {
            newPpn = physMem.alloc().ppn();
            frame_ref(newPpn) = 1;
            memcpy((char*)VA(PPN(newPpn)).va(), (char*)VA(PPN(oldPpn)).va(), FRAME_SIZE);
            pte->ppn = newPpn;
            did_cow = true;
          }
          pte->write = true;
          impl::invlpg((void *)VA{vpn}.va());
        }
        else impl::invlpg((void *)VA{vpn}.va());
      }
      else
      {
        // cache lock before page_table_lock: nothing may suspend while holding the spinlock
        auto cache = co_await area->file->mapped_blocks;
        LockGuard g(page_table_lock);
        if (!pte->write)
        {
          oldPpn = pte->ppn;
          auto cached = cache.data().get(offset);
          if (!cached.has_value() || (*cached)->ppn.ppn() != oldPpn) {
            pte->write = true;
            impl::invlpg((void *)VA{vpn}.va());
            co_return;
          }
          ASSERT(cached.has_value() && (*cached)->ppn.ppn() == oldPpn);

          newPpn = physMem.alloc().ppn();
          memcpy((char*)VA(PPN(newPpn)).va(), (char*)VA(PPN(oldPpn)).va(), FRAME_SIZE);
          pte->ppn = newPpn;
          pte->write = true;
          impl::invlpg((void *)VA{vpn}.va());

          did_cow = true;
        }
        else impl::invlpg((void *)VA{vpn}.va());
      }
      vma_lock.unlock();

      if (did_cow)
      {
        sti();
        co_await TLB::Shootdown{vpn, VPN{vpn.vpn()+1}};
        if (cow_file != nullptr ? !co_await retain_cached_page(cow_file, offset, oldPpn) : drop_ref(oldPpn))
          physMem.free(PPN{oldPpn});
      }
    }
    else {
      impl::invlpg(VA{vpn});
      vma_lock.unlock();
    }

    co_return;
  }

  if (first_free == -1) KPANIC("Fault table filled! (fault on ?)", vpn.vpn());
  auto &slot = fault_table[first_free];
  slot.done.~Future();
  new (&slot.done) Future<bool>();
  slot.vpn = vpn.vpn();
  slot.cr3 = as->cr3_phys();
  slot.refs = 1;
  fault_table_lock.unlock();

  PPN ppn = PA{0}.ppn();

  if (area->flags & VMM::MAP_ANONYMOUS)
  {
    ASSERT(area->file == nullptr);
    if (area->anonymous != nullptr) {
      LockGuard backing(area->anonymous->lock);
      auto *page = area->anonymous->pages;
      while (page && page->offset != offset) page = page->next;
      if (!page) {
        page = new VMM::SharedAnonymous::Page{area->anonymous->pages, offset, physMem.alloc()};
        area->anonymous->pages = page;
        frame_ref(page->ppn.ppn()) = 1; // backing object owns one reference
      }
      ppn = page->ppn;
      LockGuard g(page_table_lock);
      ASSERT(frame_ref(ppn.ppn()) < UINT16_MAX);
      frame_ref(ppn.ppn())++;
    } else {
      ppn = physMem.alloc(); // already zeroed
      frame_ref(ppn.ppn()) = 1;
    }
  } else
  {
    ASSERT(area->file != nullptr);

    // held across the disk read so no other fault can see a half-loaded frame
    auto cache = co_await area->file->mapped_blocks;
    if (auto cached = cache.data().get(offset); cached.has_value())
    {
      if (!priv)
      {
        if ((*cached)->refcount == 0 && --area->file->orphan_pages == 0) area->file->cache_pin = nullptr;
        (*cached)->refcount++;
        ppn = (*cached)->ppn;
      } else
      {
        ppn = physMem.alloc();
        memcpy((char*)VA(ppn).va(), (char*)VA((*cached)->ppn).va(), FRAME_SIZE);
      }
    }
    else
    {
      ppn = physMem.alloc();
      co_await area->file->read_uncached(offset, FRAME_SIZE, (char*)VA(ppn).va());
      if (!priv) // shared: publish into the page cache
        cache.data().put(offset, new Node::FileMapping{ppn, 1});
    }
  }

  bool writeable = (!is_private || priv || area->flags & VMM::MAP_ANONYMOUS) && (area->prot & VMM::PROT_WRITE);
  bool no_execute = !(area->prot & VMM::PROT_EXEC);
  impl::map(vpn, ppn, cr2 >> 47 == 0, writeable, no_execute, as->cr3);

  fault_table_lock.lock();
  fault_table[first_free].done.set(true);
  fault_table[first_free].refs--;
  fault_table_lock.unlock();

  co_return;
}

extern "C" void copy_user_access_();
extern "C" void store_user32_access_();
extern "C" void copy_user_fault_();

extern "C" [[gnu::force_align_arg_pointer]] void
pageFaultHandler(uintptr_t cr2, impl::PageFaultTrapFrame *trap_frame, const void *fpu) {
  using namespace impl;

  sti();

  TCB *t = CCB::current()->current_thread;
  uint64_t cr3 = get_cr3();
  bool gp = trap_frame->error_code >> 63;
  bool divide = trap_frame->error_code & (uint64_t{1} << 62);
  bool invalid = trap_frame->error_code & (uint64_t{1} << 61);
  bool user = (trap_frame->cs & 3) == 3;
  bool copying = !user && (trap_frame->rip == uintptr_t(copy_user_access_) ||
                           trap_frame->rip == uintptr_t(store_user32_access_));
  if (copying && (gp || !t || t->zombie || cr3 != t->process->as->cr3_phys())) {
    trap_frame->rip = uintptr_t(copy_user_fault_);
    return;
  }
  auto fault_signal = [&](int signal, uintptr_t address, int code, uint64_t trapno) {
    auto &c = t->context;
    c.rax=trap_frame->rax; c.rbx=trap_frame->rbx; c.rcx=trap_frame->rcx;
    c.rdx=trap_frame->rdx; c.rdi=trap_frame->rdi; c.rsi=trap_frame->rsi; c.rbp=trap_frame->rbp;
    c.r8=trap_frame->r8; c.r9=trap_frame->r9; c.r10=trap_frame->r10;
    c.r11=trap_frame->r11; c.r12=trap_frame->r12; c.r13=trap_frame->r13;
    c.r14=trap_frame->r14; c.r15=trap_frame->r15;
    c.rip=trap_frame->rip; c.rsp=trap_frame->rsp; c.rflags=trap_frame->rflags;
    c.fs_base=rdfsbase(); c.gs_base=Msr::KernelGSBase().read();
    memcpy(c.fpu, fpu, sizeof(c.fpu));
    // bits 61-63 of the error code only tell #UD, #DE and #GP from #PF (machine.S)
    impl::FaultInfo fault{signal, code, address, trapno, trap_frame->error_code & ~(7ull << 61)};
    if (!t->deliver_signal(fault)) {
      CCB::current()->current_thread = nullptr;
      drop_to_kernel_cr3();
      bounce_to_yield_();
    }
    t->resume();
  };
  if (divide || invalid) {
    if (user && t) fault_signal(divide ? 8 : 4, trap_frame->rip, divide ? 1 : 2, divide ? 0 : 6);
    KPANIC("CPU exception in kernel at ?", trap_frame->rip);
  }
  if (gp && user && t) fault_signal(11, 0, 128, 13);
  if (gp) KPANIC("?", "general protection fault in kernel");
  Atomic<bool> done{false};
  int signal = 0, code = 0;
  {
    auto handle = pageFault(cr2, trap_frame, done, signal, code);
    while (!done.get()) {
      TLB::poll();
      auto h = ready_queue.remove();
      if (h) h.resume();
      else pause();
    }
  }

  apply_saved_context(coroutine{{}, cr3, t});
  if (signal) {
    if (copying) trap_frame->rip = uintptr_t(copy_user_fault_);
    else if (user) fault_signal(signal, cr2, code, 14);
    else KPANIC("Kernel access fault at ? (address ?)\n", trap_frame->rip, cr2);
  }
}

extern "C" void generalProtectionHandler_();
extern "C" void divideErrorHandler_();
extern "C" void invalidOpcodeHandler_();
void VMM::init_system() {
  IDT::interrupt(0, uintptr_t(divideErrorHandler_));
  IDT::interrupt(6, uintptr_t(invalidOpcodeHandler_));
  IDT::interrupt(14, uintptr_t(pageFaultHandler_));
  IDT::interrupt(13, uintptr_t(generalProtectionHandler_));
}

sync<void> VMM::reset(StrongRef<impl::AddressSpace> as) {
  // Switch CR3 before teardown can migrate
  auto *root = (PageTableEntry*)as->cr3;

  auto *list = new DeferredFreeList();

  auto proof = co_await as->vma_list_lock;
  bool had_huge = as->huge_mappings != nullptr;
  if (vma_alive(as.operator->())) {
    for (VirtualMemoryArea *a = vma_first(as.operator->()); a; a = vma_next(as.operator->(), a)) {
      if (a->free) continue;
      if (a->file != nullptr && (a->flags & MAP_SHARED)) co_await write_back(VPN{a->base}, a->length, a->file, a->offset, root);
      LockGuard g(page_table_lock);
      unmap(*as.operator->(), root, 0, a->base, a->length, a->file, a->offset, list);
    }
  }
  vma_clear(as.operator->());
  ASSERT(!as->huge_mappings);
  if (had_huge) {
    sti();
    co_await TLB::Shootdown{VA_START.vpn(), VPN{VA_END >> LOG_FRAME_SIZE}};
  }
  co_await release_pages(list);
  proof.unlock();

  list->flush();
  delete list;
}

async<void> VMM::destroy(StrongRef<impl::AddressSpace> as) {
  co_await reset(as);

  impl::drop_to_kernel_cr3();
  physMem.free(PA{as->cr3_phys()}.ppn());
}

namespace {
SpinLock map_device_lock{};
uint64_t map_device_used = 0;
} // namespace

VA VMM::map_device(PA pa, uint64_t bytes, bool uncached) {
  using namespace impl;
  ASSERT(pa.pa() % FRAME_SIZE == 0 && bytes % FRAME_SIZE == 0);

  if (uncached) {
    ASSERT(((rdmsr(0x277) >> 24) & 0xFFu) == 0);
  }

  // the next unused byte of the region
  LockGuard g{map_device_lock};

  ASSERT(bytes <= DEVICE_BYTES - map_device_used);
  const VA start{DEVICE_START.va() + map_device_used};
  map_device_used += bytes;
  for (uint64_t i = 0; i < bytes; i += FRAME_SIZE) {
    map(VPN{VA{start.va() + i}}, PPN{PA{pa.pa() + i}}, false, true,
        false, 0, uncached);
  }
  return start;
}
