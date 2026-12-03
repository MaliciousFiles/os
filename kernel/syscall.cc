/* Copyright (C) 2026 Ahmed Gheith and contributors.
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

#include "syscall.h"
#include "process_info.h"

#include "async/async.h"
#include "async/poll_queue.h"
#include "lib/shared.h"
#include "structures/ccb.h"
#include "lib/debug.h"
#include "structures/epoll.h"
#include "structures/gdt.h"
#include "lib/handle_queue.h"
#include "structures/idt.h"
#include "machine/machine.h"
#include "structures/pcb.h"
#include "memory/physmem.h"
#include "async/sync.h"
#include "machine/x86_64.h"
#include "io/framebuffer.h"
#include "net/socket_syscalls.h"
#include "structures/polling.h"
#include "structures/eventfd.h"
#include "structures/timerfd.h"

#include <cstddef>
#include <utility>

#include "kernel_main.h"

extern "C" void syscallHandler_();

namespace {

impl::AudioOpenController audio0;

// SYSRET adds 8 for SS, 16 for CS
constexpr uint64_t SYSRET_BASE = (GDT::USER_DS & ~3) - 8;
static_assert((SYSRET_BASE + 8) == (GDT::USER_DS & ~3));
static_assert((SYSRET_BASE + 16) == (GDT::USER_CS & ~3));
// syscall loads CS from STAR[47:32] and SS = CS + 8
static_assert(GDT::KERNEL_DS == GDT::KERNEL_CS + 8);

// cleared on entry: TF, IF, DF, AC
constexpr uint64_t ENTRY_FLAGS_MASK = 0x100 | 0x200 | 0x400 | 0x40000;

constexpr uint8_t KILL_VECTOR = 52;

// struct clone_args up to tls (CLONE_ARGS_SIZE_VER0), what threads need
struct CloneArgs {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

using impl::TCB;

bool user_range(uintptr_t start, uint64_t len) {
  if (start + len < start) return false;
  return start >= VMM::VA_START.va() && start + len <= VMM::VA_END;
}

// Caller holds vma_list_lock (used only for the futex physical-page pin).
bool readable_range(TCB *t, uintptr_t addr, uint64_t len) {
  if (!VMM::vma_alive(t->process->as.operator->())) return false;
  uint64_t start = addr >> LOG_FRAME_SIZE;
  uint64_t end = (addr + len - 1) >> LOG_FRAME_SIZE;

  for (uint64_t vpn = start; vpn <= end; vpn++) {
    auto *vma = VMM::vma_find(t->process->as.operator->(), vpn);
    if (vma->free || vpn >= vma->base + vma->length ||
           !(vma->prot & VMM::PROT_READ)) return false;
  }
  return true;
}

bool read_user(void *dst, const void *src, uint64_t len) {
  return user_range(uintptr_t(src), len) && !VMM::copy_user_(dst, src, len);
}
bool write_user(void *dst, const void *src, uint64_t len) {
  return user_range(uintptr_t(dst), len) && !VMM::copy_user_(dst, src, len);
}

int64_t present_graphics_region(uintptr_t source, uint64_t stride,
                                uint32_t format, uint64_t x, uint64_t y,
                                uint64_t width, uint64_t height) {
  if (!Graphics::ready) return Syscall::ENODEV;
  if (Graphics::fb.width > UINT64_MAX / 4) return Syscall::EINVAL;

  if (x > Graphics::fb.width || y > Graphics::fb.height ||
      width > Graphics::fb.width - x || height > Graphics::fb.height - y)
    return Syscall::EINVAL;
  if (width == 0 || height == 0) return 0;
  if (!Graphics::supported_format(format) || source == 0) return Syscall::EINVAL;

  const uint64_t x_bytes = x * 4;
  const uint64_t row_bytes = width * 4;
  const uint64_t source_row_end = x_bytes + row_bytes;
  if (stride < source_row_end || y > (UINT64_MAX - x_bytes) / stride)
    return Syscall::EINVAL;
  const uint64_t source_offset = y * stride + x_bytes;
  if (source_offset > UINT64_MAX - row_bytes ||
      height - 1 > (UINT64_MAX - source_offset - row_bytes) / stride)
    return Syscall::EINVAL;
  const uint64_t source_bytes = source_offset + (height - 1) * stride + row_bytes;
  if (!user_range(source, source_bytes)) return Syscall::EFAULT;

  // Keep userspace faults outside the framebuffer writer lock.
  constexpr uint64_t CHUNK_BYTES = 8192;
  uint8_t bounce[CHUNK_BYTES];
  for (uint64_t row = 0; row < height; ++row) {
    for (uint64_t x_bytes = 0; x_bytes < row_bytes;) {
      const uint64_t bytes = std::min<uint64_t>(CHUNK_BYTES, row_bytes - x_bytes);
      const uintptr_t address = source + source_offset + row * stride + x_bytes;
      if (!read_user(bounce, reinterpret_cast<void *>(address), bytes))
        return Syscall::EFAULT;
      Graphics::write_pixels(y + row, x + x_bytes / 4, bounce, bytes / 4, format);
      x_bytes += bytes;
    }
  }
  return 0;
}

int64_t present_graphics(uintptr_t source, uint64_t stride, uint32_t format) {
  return present_graphics_region(source, stride, format, 0, 0,
                                 Graphics::fb.width, Graphics::fb.height);
}

struct LinuxStat {
  uint64_t dev, ino, nlink;
  uint32_t mode, uid, gid, pad;
  uint64_t rdev;
  int64_t size, blksize, blocks;
  uint64_t atimeSec, atimeNsec;
  uint64_t mtimeSec, mtimeNsec;
  uint64_t ctimeSec, ctimeNsec;
  int64_t reserved[3];
};

static_assert(sizeof(LinuxStat) == 144);
static_assert(offsetof(LinuxStat, mode) == 24);
static_assert(offsetof(LinuxStat, size) == 48);
static_assert(offsetof(LinuxStat, reserved) == 120);

sync<void> statNode(Node *node, LinuxStat &stat) {
  auto proof = co_await node->inode.readonly();
  const auto &inode = proof.data();

  stat.dev = 1; // one ext2 filesystem
  stat.ino = node->number;
  stat.nlink = inode.links_count;
  stat.mode = inode.mode;
  stat.uid = inode.uid;
  stat.gid = inode.gid;
  stat.size = inode.size_low;
  stat.blksize = node->block_size;
  stat.blocks = inode.sectors;
  stat.atimeSec = inode.atime;
  stat.mtimeSec = inode.mtime;
  stat.ctimeSec = inode.ctime;
}

sync<int64_t> statFd(TCB *t, uint64_t fd, void *out) {
  auto file = t->process->fd_table.get(fd);
  if (file == nullptr) co_return Syscall::EBADF;

  LinuxStat stat{};
  if (auto *seeking = file->seeking()) {
    co_await statNode(seeking->file.operator->(), stat);
  } else {
    // Basic metadata for the console and pipes.
    stat.dev = 2;
    stat.nlink = 1;
    stat.blksize = FRAME_SIZE;
    if (file->type == impl::CONSOLE) {
      stat.mode = Ext2Inode::CharacterDevice | 0620;
      stat.rdev = 0x101;
    } else {
      stat.mode = Ext2Inode::FIFO | 0600;
    }
  }

  // The inode lock is released before copying to user memory.
  if (!write_user(out, &stat, sizeof(stat))) co_return Syscall::EFAULT;
  co_return 0;
}

constexpr uint64_t PATH_MAX = 4096;

struct Path { char bytes[PATH_MAX]; };
int64_t copy_path(const char *path, char *out) {
  for (uint64_t i = 0; i < PATH_MAX; i++) {
    uintptr_t addr = (uintptr_t)path + i;

    if (!read_user(out + i, (void*)addr, 1)) return Syscall::EFAULT;
    if (out[i] == '\0') return i == 0 ? Syscall::ENOENT : 0;
  }

  return Syscall::ENAMETOOLONG;
}

// Keep 4 KiB out of suspended dispatch frames
sync<uint64_t> getcwd(TCB *t, char *buf, uint64_t size) {
  if (size == 0) co_return Syscall::ERANGE;
  char path[PATH_MAX];
  uint64_t pos = PATH_MAX - 1;
  path[pos] = '\0';
  auto dir = t->process->get_cwd();
  while (dir->number != impl::fs->root->number) {
    auto parent = co_await impl::fs->find(dir, "..");
    if (parent.error) co_return parent.error;
    auto entry = co_await parent.file->entry_it([number = dir->number](DirectoryEntryHeader *e, uint32_t) {
      return e->inode == number;
    });
    if (entry == nullptr) co_return Syscall::ENOENT;
    uint64_t len = entry->name_length_low;
    if (pos < len + 1) co_return Syscall::ENAMETOOLONG;
    pos -= len;
    memcpy(path + pos, entry.operator->() + 1, len);
    path[--pos] = '/';
    dir = parent.file;
  }
  if (pos == PATH_MAX - 1) path[--pos] = '/';
  uint64_t len = PATH_MAX - pos;
  if (size < len) co_return Syscall::ERANGE;
  if (!write_user(buf, path + pos, len)) co_return Syscall::EFAULT;
  co_return len;
}

// copies a NULL-terminated array of NUL-terminated user strings (argv/envp) into kernel memory
char **copy_strings(uintptr_t list, uint64_t &budget, int64_t &error) {
  if (list == 0) return new char*[1]{nullptr};

  uint64_t n = 0;
  while (true) {
    char *s;
    if (n >= budget / sizeof(char*)) { error = Syscall::E2BIG; return nullptr; }
    if (!read_user(&s, (void*)(list + n*sizeof(char*)), sizeof(s))) return nullptr;
    if (s == nullptr) break;
    n++;
  }

  budget -= n * sizeof(char*);
  char **out = new char*[n+1]();
  for (uint64_t i = 0; i < n; i++) {
    char *s;
    if (!read_user(&s, (void*)(list + i*sizeof(char*)), sizeof(s))) { impl::free_strings(out); return nullptr; }
    uint64_t len = 0;
    while (true) {
      char ch;
      if (len >= budget) {
        error = Syscall::E2BIG;
        impl::free_strings(out);
        return nullptr;
      }
      if (!read_user(&ch, (void*)(uintptr_t(s) + len), 1)) {
        impl::free_strings(out);
        return nullptr;
      }
      if (ch == '\x00') break;
      len++;
    }

    out[i] = new char[len+1];
    if (!read_user(out[i], s, len+1)) { impl::free_strings(out); return nullptr; }
    out[i][len] = '\0';
    budget -= len + 1;
  }
  out[n] = nullptr;
  return out;
}

constexpr uint64_t MAX_WRITE = 256;

bool store_tid(uint64_t addr, int value) {
  return user_range(addr, sizeof(value)) && !VMM::store_user32_((uint32_t*)addr, value);
}

// User copies may fault, keep outside file locks
sync<uint64_t> buffered_io(impl::OpenFile *file, char *buf, uint64_t len, bool writing) {
  char bounce[FRAME_SIZE];
  uint64_t total = 0;
  while (total < len && !impl::current_thread_dead()) {
    uint64_t n = std::min<uint64_t>(FRAME_SIZE, len - total);
    uint64_t left = writing ? VMM::copy_user_(bounce, buf + total, n) : 0;
    if (left == n) co_return total ? total : Syscall::EFAULT;
    int64_t count = writing ? co_await file->write(bounce, n - left) : co_await file->read(bounce, n);
    if (count < 0) co_return total ? total : count;
    if (impl::current_thread_dead()) break;
    if (!writing) {
      left = VMM::copy_user_(buf + total, bounce, count);
      count -= left;
    }
    total += count;
    if (left) co_return total ? total : Syscall::EFAULT;
    if (uint64_t(count) < n || !(writing || file->type == impl::SEEKING)) break;
  }
  co_return total;
}

struct FutexKey {
  uint64_t space, address;
  bool operator==(const FutexKey &) const = default;
};

FutexKey futex_key(TCB *t, uintptr_t addr, bool priv) {
  auto as = t->process->as;
  auto *area = VMM::vma_find(as.operator->(), addr >> LOG_FRAME_SIZE);
  if (!priv && (area->flags & VMM::MAP_SHARED))
    return {0, VMM::physical_address(addr)};
  return {as->cr3_phys(), addr};
}

struct FutexWait : impl::SignalWait {
  const uint32_t *word;
  uint32_t expected;
  BlockingLock::Proof &mapping;

  FutexWait(FutexKey key, const uint32_t *word, uint32_t expected,
            BlockingLock::Proof &mapping, uint64_t deadline, uint32_t bits)
      : SignalWait({impl::WaitKey::Futex, key.space, key.address}, deadline, bits),
        word(word), expected(expected), mapping(mapping) {}

  bool await_suspend(std::coroutine_handle<> handle) {
    LockGuard g{lock};
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != expected) {
      result = Syscall::EAGAIN;
      return false;
    }
    bool suspended = arm(handle);
    if (suspended) mapping.unlock();
    return suspended;
  }
};

uint32_t futex_wake(FutexKey key, uint32_t count, uint32_t bits = UINT32_MAX) {
  return impl::SignalWait::wake({impl::WaitKey::Futex, key.space, key.address}, count, bits);
}

sync<int64_t> spawn_thread(TCB *t, uint64_t flags, uint64_t child_rsp, uint64_t parent_tid, uint64_t child_tid, uint64_t tls) {
  constexpr uint64_t REQUIRED = Syscall::CLONE_VM | Syscall::CLONE_SIGHAND | Syscall::CLONE_THREAD;
  constexpr uint64_t ALLOWED = REQUIRED | Syscall::CLONE_FS | Syscall::CLONE_FILES | Syscall::CLONE_SYSVSEM |
      Syscall::CLONE_SETTLS | Syscall::CLONE_PARENT_SETTID | Syscall::CLONE_CHILD_CLEARTID;
  if ((flags & REQUIRED) != REQUIRED || (flags & ~ALLOWED)) co_return Syscall::EINVAL;
  if (child_rsp < 16 || !user_range(child_rsp - 16, 16)) co_return Syscall::EFAULT;
  if ((flags & Syscall::CLONE_PARENT_SETTID) && !user_range(parent_tid, sizeof(int))) co_return Syscall::EFAULT;
  if ((flags & Syscall::CLONE_CHILD_CLEARTID) && !user_range(child_tid, sizeof(int))) co_return Syscall::EFAULT;
  auto alive = co_await t->process->alive_threads;
  if (alive.data() == 0) co_return Syscall::EAGAIN;
  const uint64_t tid = TCB::provision_tid();
  StrongRef<TCB> child{new TCB{t->process, t->context, tid}};
  child->self = WeakRef{child};
  child->anchor = child;
  child->blocked_signals = t->blocked_signals;
  child->no_new_privs = t->no_new_privs;
  child->context.rax = 0;
  child->context.rsp = child_rsp;
  if (flags & Syscall::CLONE_SETTLS) child->context.fs_base = tls;
  if (flags & Syscall::CLONE_CHILD_CLEARTID) child->clear_tid_addr = child_tid;
  if ((flags & Syscall::CLONE_PARENT_SETTID) && !store_tid(parent_tid, (int)tid)) {
    child->anchor = nullptr;
    co_return Syscall::EFAULT;
  }
  {
    LockGuard g{t->process->signal_lock};
    if (t->process->finished || t->zombie) {
      child->anchor = nullptr;
      co_return Syscall::ESRCH;
    }
    memcpy(child->name, t->name, sizeof(child->name));
    t->process->tail->next_process = child.operator->();
    t->process->tail = child.operator->();
  }
  alive.data() += 1;
  alive.unlock();
  impl::thread_queue.add(child);
  co_return (int64_t)tid;
}

sync<uint64_t> dispatch(TCB *t) {
  UserContext &c = t->context;
  const auto &retry = t->futex_restart;
  bool retry_futex = retry.active && c.rax == Syscall::FUTEX && c.rip == retry.instruction &&
                     c.rdi == retry.address && c.rsi == retry.operation && c.rdx == retry.value &&
                     c.r10 == retry.timeout && c.r9 == retry.bits;
  uint64_t retry_deadline = retry.deadline;
  if (c.rax != Syscall::RT_SIGRETURN) {
    t->futex_restart.active = false;
    t->syscall_deadline = UINT64_MAX;
    t->syscall_number = c.rax;
    t->syscall_restartable = c.rax == Syscall::READ || c.rax == Syscall::WRITE ||
                             c.rax == Syscall::FUTEX;
  }
  switch (c.rax) {
  case Syscall::GRAPHICS_FILL: {
    auto present_guard = co_await Graphics::present_lock;
    co_return Graphics::fill(uint32_t(c.rdi)) ? 0 : Syscall::ENODEV;
  }
  case Syscall::GRAPHICS_GET_INFO: {
    // you'll never guess what this syscall does
    if (!Graphics::ready) co_return Syscall::ENODEV;
    auto info = Graphics::info();
    if (!write_user(reinterpret_cast<void *>(c.rdi), &info, sizeof(info)))
      co_return Syscall::EFAULT;
    co_return 0;
  }
  case Syscall::GRAPHICS_PRESENT: {
    auto present_guard = co_await Graphics::present_lock;
    co_return present_graphics(c.rdi, c.rsi, uint32_t(c.rdx));
  }
  case Syscall::GRAPHICS_PRESENT_RECT: {
    auto present_guard = co_await Graphics::present_lock;
    const uint64_t origin = c.r10;
    co_return present_graphics_region(c.rdi, c.rsi, uint32_t(c.rdx),
                                      uint32_t(origin), uint32_t(origin >> 32),
                                      c.r8, c.r9);
  }
  case Syscall::UNAME:
  case Syscall::SYSINFO:
  case Syscall::GETUID:
  case Syscall::GETEUID:
  case Syscall::GETGID:
  case Syscall::GETEGID:
  case Syscall::PRCTL:
  case Syscall::SCHED_GETAFFINITY:
  case Syscall::PRLIMIT64:
    co_return co_await process_info(t);
  case Syscall::READ: {

    uint64_t fd = c.rdi;
    auto *buf = (char *)c.rsi;
    uint64_t len = c.rdx;

    if (len == 0) co_return 0;
    if (!user_range((uintptr_t)buf, len)) co_return Syscall::EFAULT;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;
    if (!file->rd) co_return Syscall::EBADF;

    if (file->type == impl::PIPE) co_return co_await file->read(buf, len); // copies out transactionally
    if (file->type == impl::SOCKET) co_return co_await Net::socket_read(file, buf, len);
    co_return co_await buffered_io(file.operator->(), buf, len, false);
  }
  case Syscall::PREAD64: {
    uint64_t fd = c.rdi;
    auto *buf = reinterpret_cast<char *>(c.rsi);
    uint64_t len = c.rdx;
    int64_t offset = static_cast<int64_t>(c.r10);

    if (offset < 0) co_return Syscall::EINVAL;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr || !file->rd) co_return Syscall::EBADF;

    auto *seeking = file->seeking();
    if (seeking == nullptr) co_return Syscall::ESPIPE;
    if (co_await seeking->file->is_dir()) co_return Syscall::EISDIR;
    if (len == 0) co_return 0;
    if (!user_range(reinterpret_cast<uintptr_t>(buf), len)) co_return Syscall::EFAULT;

    char bounce[FRAME_SIZE];
    uint64_t total = 0;
    uint64_t pos = static_cast<uint64_t>(offset);

    //ext2 takes a 32-bit offset, so keep each read inside its range
    while (total < len && pos < UINT32_MAX && !impl::current_thread_dead()) {
      uint64_t chunk = std::min<uint64_t>(FRAME_SIZE, len - total);
      chunk = std::min<uint64_t>(chunk, UINT32_MAX - pos);

      int64_t count = co_await seeking->file->read_all(pos, chunk, bounce);
      if (count < 0) co_return total ? total : count;
      if (count == 0 || impl::current_thread_dead()) break;

      //copy out after the file read so a user page fault happens outside it
      uint64_t left = VMM::copy_user_(buf + total, bounce, count);
      total += count - left;
      if (left) co_return total ? total : Syscall::EFAULT;

      pos += count;
      if (static_cast<uint64_t>(count) < chunk) break;
    }

    co_return total;
  }
  case Syscall::WRITE: {

    uint64_t fd = c.rdi;
    auto *buf = (char *)c.rsi;
    uint64_t len = c.rdx;

    if (len == 0) co_return 0;
    if (!user_range((uintptr_t)buf, len)) co_return Syscall::EFAULT;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;
    if (!file->wr) co_return Syscall::EBADF;

    if (file->type == impl::SOCKET) co_return co_await Net::socket_write(file, buf, len);
    if (file->type == impl::AUDIO) co_return co_await file->write(buf, len);
    co_return co_await buffered_io(file.operator->(), buf, len, true);
  }
  case Syscall::WRITEV: {
    struct Iovec {
      uintptr_t base;
      uint64_t len;
    };

    uint64_t fd = c.rdi;
    uintptr_t iov = c.rsi;
    uint64_t count = c.rdx;

    if (count > 1024) co_return Syscall::EINVAL;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr || !file->wr) co_return Syscall::EBADF;
    if (count == 0) co_return 0;
    if (!user_range(iov, count * sizeof(Iovec))) co_return Syscall::EFAULT;

    uint64_t total = 0;
    for (uint64_t i = 0; i < count && !impl::current_thread_dead(); i++) {
      Iovec entry;
      auto *addr = reinterpret_cast<const void *>(iov + i * sizeof(Iovec));

      //copy the descriptor before using its buffer address
      if (!read_user(&entry, addr, sizeof(entry))) {
        co_return total ? total : Syscall::EFAULT;
      }
      if (entry.len == 0) continue;
      if (!user_range(entry.base, entry.len)) {
        co_return total ? total : Syscall::EFAULT;
      }

      auto *buf = reinterpret_cast<char *>(entry.base);
      int64_t written = co_await buffered_io(file.operator->(), buf, entry.len, true);
      if (written < 0) co_return total ? total : written;

      total += written;

      //stop here if only part of this buffer was written
      if (static_cast<uint64_t>(written) < entry.len) break;
    }

    co_return total;
  }
  case Syscall::SOCKET:
  case Syscall::SOCKETPAIR:
  case Syscall::BIND:
  case Syscall::LISTEN:
  case Syscall::ACCEPT:
  case Syscall::ACCEPT4:
  case Syscall::CONNECT:
  case Syscall::SENDTO:
  case Syscall::RECVFROM:
  case Syscall::SENDMSG:
  case Syscall::RECVMSG:
  case Syscall::SENDMMSG:
  case Syscall::RECVMMSG:
  case Syscall::SHUTDOWN:
  case Syscall::GETSOCKNAME:
  case Syscall::GETPEERNAME:
  case Syscall::SETSOCKOPT:
  case Syscall::GETSOCKOPT:
    co_return co_await Net::socket_syscall(t);
  case Syscall::FCNTL: {
    uint64_t fd = c.rdi;
    uint64_t arg = c.rdx;
    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;
    switch (c.rsi) {
    case Syscall::F_GETFD: {
      int64_t cloexec = t->process->fd_table.get_cloexec(fd);
      co_return cloexec < 0 ? cloexec : (cloexec ? Syscall::FD_CLOEXEC : 0);
    }
    case Syscall::F_SETFD: co_return t->process->fd_table.set_cloexec(fd, arg & Syscall::FD_CLOEXEC);
    case Syscall::F_GETFL: {
      uint64_t flags = file->rd && file->wr ? Syscall::O_RDWR : file->wr ? Syscall::O_WRONLY : Syscall::O_RDONLY;
      if (file->is_nonblocking()) flags |= Syscall::O_NONBLOCK;
      co_return flags;
    }
    case Syscall::F_SETFL:
      file->set_nonblocking(arg & Syscall::O_NONBLOCK);
      co_return 0;
    default: co_return Syscall::EINVAL;
    }
  }
  case Syscall::SCHED_YIELD: {
    co_await yield();
    co_return 0;
  }
  case Syscall::GETTIMEOFDAY: {
    if (c.rdi) {
      uint64_t elapsed = rdtsc() - Sys::start_tsc;
      struct { int64_t sec, usec; } time{
          Sys::boot_unix_time + int64_t(elapsed / Sys::tsc_hz),
          int64_t((elapsed % Sys::tsc_hz) * 1000000 / Sys::tsc_hz)};
      if (!write_user((void*)c.rdi, &time, sizeof(time))) co_return Syscall::EFAULT;
    }
    if (c.rsi) {
      // No timezone configuration: report UTC, as Linux does by default.
      struct { int32_t minuteswest, dsttime; } timezone{};
      if (!write_user((void*)c.rsi, &timezone, sizeof(timezone))) co_return Syscall::EFAULT;
    }
    co_return 0;
  }
  case Syscall::CLOCK_GETTIME:
  case Syscall::CLOCK_GETRES: {
    if (c.rdi != Syscall::CLOCK_REALTIME && c.rdi != Syscall::CLOCK_MONOTONIC &&
        c.rdi != Syscall::CLOCK_BOOTTIME) co_return Syscall::EINVAL;
    struct { int64_t sec, nsec; } time{};
    if (c.rax == Syscall::CLOCK_GETRES) {
      time.nsec = std::max<uint64_t>(1, (1000000000 + Sys::tsc_hz - 1) / Sys::tsc_hz);
      if (!c.rsi) co_return 0;
    } else {
      uint64_t elapsed = rdtsc() - Sys::start_tsc;
      time.sec = elapsed / Sys::tsc_hz;
      time.nsec = (elapsed % Sys::tsc_hz) * 1000000000 / Sys::tsc_hz;
      if (c.rdi == Syscall::CLOCK_REALTIME) time.sec += Sys::boot_unix_time;
    }
    co_return write_user((void*)c.rsi, &time, sizeof(time)) ? 0 : Syscall::EFAULT;
  }
  case Syscall::NANOSLEEP:
  case Syscall::CLOCK_NANOSLEEP: {
    bool clock_sleep = c.rax == Syscall::CLOCK_NANOSLEEP;
    uint64_t clock = clock_sleep ? c.rdi : Syscall::CLOCK_MONOTONIC;
    uint64_t flags = clock_sleep ? c.rsi : 0;
    uint64_t request = clock_sleep ? c.rdx : c.rdi;
    uint64_t remaining = clock_sleep ? c.r10 : c.rsi;
    if ((clock != Syscall::CLOCK_REALTIME && clock != Syscall::CLOCK_MONOTONIC &&
         clock != Syscall::CLOCK_BOOTTIME) || (flags & ~uint64_t{1})) co_return Syscall::EINVAL;
    struct Timespec { int64_t sec, nsec; } req;
    if (!read_user(&req, (void*)request, sizeof(req))) co_return Syscall::EFAULT;
    if (req.sec < 0 || req.nsec < 0 || req.nsec >= 1000000000) co_return Syscall::EINVAL;
    __uint128_t ticks = __uint128_t(req.sec) * Sys::tsc_hz +
        uint64_t(req.nsec) * (Sys::tsc_hz / 1000000000) +
        (uint64_t(req.nsec) * (Sys::tsc_hz % 1000000000) + 999999999) / 1000000000;
    if (flags) {
      if (clock == Syscall::CLOCK_REALTIME) {
        __uint128_t boot = __uint128_t(Sys::boot_unix_time) * Sys::tsc_hz;
        ticks = ticks > boot ? ticks - boot : 0;
      }
      ticks += Sys::start_tsc;
    } else ticks += rdtsc();
    uint64_t deadline = ticks >= UINT64_MAX ? UINT64_MAX - 1 : uint64_t(ticks);
    if (deadline <= rdtsc()) co_return 0;
    int64_t result = co_await impl::sleep_until(deadline);
    if (result == Syscall::EINTR) {
      if (remaining && !flags) {
        uint64_t now = rdtsc(), left = deadline > now ? deadline - now : 0;
        Timespec rem{int64_t(left / Sys::tsc_hz),
                     int64_t(((left % Sys::tsc_hz) * 1000000000 + Sys::tsc_hz - 1) / Sys::tsc_hz)};
        if (rem.nsec == 1000000000) { ++rem.sec; rem.nsec = 0; }
        if (!write_user((void*)remaining, &rem, sizeof(rem))) co_return Syscall::EFAULT;
      }
      co_return result;
    }
    co_return 0;
  }
  case Syscall::ALARM: {
    LockGuard g{t->process->signal_lock};
    uint64_t now = rdtsc(), old = t->process->alarm_deadline;
    if (old && old <= now && !t->process->ignores(14))
      impl::PCB::queue_signal(t->process->pending, t->process->signal_source, t->process->signal_rt_queue, 14, {0, impl::PCB::SI_KERNEL});
    t->process->alarm_deadline = uint32_t(c.rdi) ? now + uint64_t(uint32_t(c.rdi))*Sys::tsc_hz : 0;
    co_return old > now ? (old-now + Sys::tsc_hz-1)/Sys::tsc_hz : 0;
  }
  case Syscall::KILL: {
    int64_t pid = int32_t(c.rdi);
    uint32_t sig = c.rsi;
    if (pid <= 0 || (sig && !impl::PCB::valid_signal(sig))) co_return Syscall::EINVAL;
    co_return impl::PCB::send_signal(pid, sig, t->process->pid);
  }

  // tgkill: sig to thread tid of process tgid only
  // 0, or ESRCH if there's no such live thread
  case Syscall::TGKILL: {
    // tgkill(tgid, tid, sig)
    int64_t tgid = int32_t(c.rdi);
    int64_t tid = int32_t(c.rsi);
    uint32_t sig = c.rdx;

    // validate tgid, tid, and sig
    if (tgid <= 0 || tid <= 0 || (sig && !impl::PCB::valid_signal(sig))) co_return Syscall::EINVAL;
    co_return impl::PCB::send_thread_signal(tgid, tid, sig, t->process->pid);
  }

  // tkill: like tgkill, without the tgid
  case Syscall::TKILL: {
    // tkill(tid, sig)
    int64_t tid = int32_t(c.rdi);
    uint32_t sig = c.rsi;

    // validate tid and sig
    if (tid <= 0 || (sig && !impl::PCB::valid_signal(sig))) co_return Syscall::EINVAL;
    auto target = impl::PCB::find_thread(tid);
    if (target == nullptr) co_return Syscall::ESRCH;
    co_return impl::PCB::send_thread_signal(target->process->pid, tid, sig, t->process->pid);
  }
  case Syscall::RT_SIGACTION: {
    uint32_t sig = c.rdi;
    if (!impl::PCB::valid_signal(sig) || c.r10 != 8) co_return Syscall::EINVAL;
    if (c.rsi && (sig == impl::PCB::SIGKILL || sig == impl::PCB::SIGSTOP)) co_return Syscall::EINVAL;
    impl::PCB::SignalAction action, old;
    if (c.rsi) {
      constexpr uint64_t ALLOWED_FLAGS = Syscall::SA_NOCLDSTOP | Syscall::SA_NOCLDWAIT | Syscall::SA_SIGINFO |
          Syscall::SA_RESTORER | Syscall::SA_ONSTACK | Syscall::SA_RESTART | Syscall::SA_NODEFER | Syscall::SA_RESETHAND;
      if (!read_user(&action, (void*)c.rsi, sizeof(action))) co_return Syscall::EFAULT;
      if (action.flags & ~ALLOWED_FLAGS) co_return Syscall::EINVAL;
      action.mask &= impl::PCB::BLOCKABLE;
    }
    {
      // the thread list, to discard the signal from every thread if it's now ignored
      auto threads = co_await t->process->alive_threads;
      LockGuard g{t->process->signal_lock};
      old = t->process->actions[sig];
      if (c.rsi) {
        t->process->actions[sig] = action;

        // if the signal ignored and the proc not finished: discard the signal
        if (t->process->ignores(sig) && !t->process->finished) {
          uint64_t bit = impl::PCB::sig_bit(sig);
          t->process->pending &= ~bit;
          t->process->signal_rt_queue.discard(bit);
          // discard the signal 
          for (TCB *s = t->process->leader; s; s = s->next_process) {
            s->thread_pending &= ~bit;
            s->thread_rt_queue.discard(bit);
          }
        }
      }
    }
    if (c.rdx && !write_user((void*)c.rdx, &old, sizeof(old))) co_return Syscall::EFAULT;
    co_return 0;
  }
  case Syscall::RT_SIGPROCMASK: {
    // rt_sigprocmask(how, set, oldset, sigsetsize). A signal this unblocks
    // is delivered on the way back to user mode (TCB::resume).
    uint64_t how = c.rdi;
    auto *set_addr = (void*)c.rsi;
    auto *old_addr = (void*)c.rdx;
    if (c.r10 != 8) co_return Syscall::EINVAL;

    uint64_t set = 0;
    if (set_addr) {
      if (how != Syscall::SIG_BLOCK && how != Syscall::SIG_UNBLOCK && how != Syscall::SIG_SETMASK) co_return Syscall::EINVAL;
      if (!read_user(&set, set_addr, sizeof(set))) co_return Syscall::EFAULT;
    }

    uint64_t old;
    {
      LockGuard g{t->process->signal_lock};
      old = t->blocked_signals;
      if (set_addr) {
        uint64_t blocked = how == Syscall::SIG_BLOCK ? old | set : how == Syscall::SIG_UNBLOCK ? old & ~set : set;
        t->blocked_signals = blocked & impl::PCB::BLOCKABLE;
      }
    }
    if (old_addr && !write_user(old_addr, &old, sizeof(old))) co_return Syscall::EFAULT;
    co_return 0;
  }
  case Syscall::RT_SIGPENDING: {
    // rt_sigpending(set, sigsetsize): the pending signals the thread blocks
    if (c.rsi > 8) co_return Syscall::EINVAL;
    uint64_t set;
    {
      // get the pending signals
      LockGuard g{t->process->signal_lock};
      set = (t->process->pending | t->thread_pending) & t->blocked_signals;
    }

    // write the pending signals to the user space
    if (c.rsi && !write_user((void*)c.rdi, &set, c.rsi)) co_return Syscall::EFAULT;
    co_return 0;
  }

  // sigaltstack: the calling threads stack for SA_ONSTACK handlers
  case Syscall::SIGALTSTACK: {
    // sigaltstack(ss, old_ss), stack_t: ss_sp, ss_flags (an int, padded), ss_size
    struct StackT { 
      uint64_t sp; 
      uint32_t flags, pad; 
      uint64_t size; 
    };
    StackT old{t->altstack.sp, t->altstack_flags(t->context.rsp), 0, t->altstack.size};
    if (c.rdi) {
      StackT ss;
      if (!read_user(&ss, (void*)c.rdi, sizeof(ss))) co_return Syscall::EFAULT;
      
      // a handler can't move the stack it's running on
      if (old.flags == impl::PCB::SS_ONSTACK) co_return Syscall::EPERM;
      
      // SS_ONSTACK is accepted and means 0; no SS_AUTODISARM
      if (ss.flags == impl::PCB::SS_DISABLE) {
        t->altstack = {};
      } else if (ss.flags == 0 || ss.flags == impl::PCB::SS_ONSTACK) {
        if (ss.size < Syscall::MINSIGSTKSZ) co_return Syscall::ENOMEM;
        t->altstack.sp = ss.sp;
        t->altstack.size = ss.size;
        t->altstack.flags = 0;
      } else {
        co_return Syscall::EINVAL;
      }
    }
    if (c.rsi && !write_user((void*)c.rsi, &old, sizeof(old))) co_return Syscall::EFAULT;
    co_return 0;
  }
  case Syscall::RT_SIGRETURN:
    if (!t->restore_signal()) { t->process->terminate(11); co_return 0; }
    co_return t->context.rax;
  case Syscall::FUTEX: {
    uintptr_t addr = c.rdi;
    uint32_t op = c.rsi;
    bool priv = op & Syscall::FUTEX_PRIVATE_FLAG;
    bool realtime = op & Syscall::FUTEX_CLOCK_REALTIME;
    op &= ~(Syscall::FUTEX_PRIVATE_FLAG | Syscall::FUTEX_CLOCK_REALTIME);
    bool waiting = op == Syscall::FUTEX_WAIT || op == Syscall::FUTEX_WAIT_BITSET;
    if (!waiting && op != Syscall::FUTEX_WAKE && op != Syscall::FUTEX_WAKE_BITSET) co_return Syscall::ENOSYS;
    if (realtime && op != Syscall::FUTEX_WAIT_BITSET) co_return Syscall::ENOSYS;
    uint32_t bits = (op == Syscall::FUTEX_WAIT_BITSET || op == Syscall::FUTEX_WAKE_BITSET) ? uint32_t(c.r9) : UINT32_MAX;
    if (!bits) co_return Syscall::EINVAL;
    uint64_t deadline = UINT64_MAX;
    if (retry_futex) deadline = retry_deadline;
    else if (waiting && c.r10) {
      struct { int64_t sec, nsec; } timeout;
      if (!read_user(&timeout, (void*)c.r10, sizeof(timeout))) co_return Syscall::EFAULT;
      if (timeout.sec < 0 || timeout.nsec < 0 || timeout.nsec >= 1000000000) co_return Syscall::EINVAL;
      __uint128_t ticks = __uint128_t(timeout.sec) * Sys::tsc_hz +
          (uint64_t(timeout.nsec) * (Sys::tsc_hz / 1000000000) +
           (uint64_t(timeout.nsec) * (Sys::tsc_hz % 1000000000) + 999999999) / 1000000000);
      if (op == Syscall::FUTEX_WAIT) ticks += rdtsc();
      else {
        if (realtime) {
          __uint128_t boot = __uint128_t(Sys::boot_unix_time) * Sys::tsc_hz;
          ticks = ticks > boot ? ticks - boot : 0;
        }
        ticks += Sys::start_tsc;
      }
      deadline = ticks >= UINT64_MAX ? UINT64_MAX - 1 : uint64_t(ticks);
    }
    t->syscall_deadline = deadline;
    if (addr % sizeof(uint32_t)) co_return Syscall::EINVAL;
    if (!user_range(addr, sizeof(uint32_t))) co_return Syscall::EFAULT;
    if (!waiting && int32_t(c.rdx) < 0) co_return Syscall::EINVAL;
    if (priv && !waiting)
      co_return futex_wake({t->process->as->cr3_phys(), addr}, uint32_t(c.rdx), bits);

    for (;;) {
      auto mapping = co_await t->process->as->vma_list_lock;
      if (!readable_range(t, addr, sizeof(uint32_t))) co_return Syscall::EFAULT;
      uint64_t physical = VMM::physical_address(addr);
      if (physical == 0) {
        mapping.unlock();
        // Fault in before taking the queue lock; a fault may itself block.
        uint32_t word;
        if (!read_user(&word, (void*)addr, sizeof(word))) co_return Syscall::EFAULT;
        continue;
      }
      auto key = futex_key(t, addr, priv);
      if (!waiting) co_return futex_wake(key, uint32_t(c.rdx), bits);
      FutexWait waiter{key, VA{PA{physical}}, uint32_t(c.rdx), mapping, deadline, bits};
      co_return co_await waiter;
    }
  }
  case Syscall::EXIT:
  case Syscall::EXIT_GROUP: {
    auto proof = co_await t->process->alive_threads;
    if (t->zombie) co_return 0;

    co_await t->clear_tid();
    t->exit_code.set(c.rdi);

    if (c.rax == Syscall::EXIT_GROUP) {
      for (TCB *s = t->process->leader; s; s = s->next_process) {
        if (s == t || s->zombie) continue;
        co_await s->clear_tid();
        s->zombie = true;
        s->exit_code.set(c.rdi);
      }
      t->zombie = true;
      proof.data() = 0;

      impl::SignalWait::notify(t->process.operator->());
      t->process->finish(c.rdi);
      co_return 0;
    }

    t->zombie = true;
    if (--proof.data() == 0)
    {
      TCB *z = t->process->leader; while (z) { ASSERT(z->zombie); z = z->next_process; }
      t->process->finish(c.rdi);
        } else if (t->stack_size != 0) {
      // clone3 stacks belong to the caller (pthread_join unmaps them).
      // stacks from setup_stack have guard page, unmap that too
      co_await VMM::munmap(VA{t->stack_base - t->guard_size},
                           t->stack_size + t->guard_size);
    }
    co_return 0;
  }
  case Syscall::BRK: co_return co_await VMM::brk(c.rdi);
  case Syscall::MINCORE: co_return co_await VMM::mincore(c.rdi, c.rsi, (unsigned char*)c.rdx);
  case Syscall::MADVISE:
    if (!user_range(c.rdi, c.rsi)) co_return Syscall::ENOMEM;
    co_return co_await VMM::madvise(c.rdi, c.rsi, c.rdx);
  case Syscall::MMAP: {
    // mmap(addr, length, prot, flags, fd, offset), anonymous only
    auto *addr = (char*)c.rdi;
    uint64_t length = c.rsi;
    uint64_t prot = c.rdx;
    uint64_t flags = c.r10 & ~uint64_t(VMM::MAP_KERNEL_STACK);
    uint64_t fd = c.r8;
    uint64_t offset = c.r9;
    flags &= ~uint64_t(VMM::VMA_DENY_WRITE);

    StrongRef<Node> file{};
    if (!(flags & VMM::MAP_ANONYMOUS)) {
      auto of = t->process->fd_table.get(fd);
      if (of == nullptr) co_return Syscall::EBADF;
      if (!of->rd) co_return Syscall::EACCES;
      if (of->type != impl::SEEKING || co_await of->seeking()->file->is_dir()) co_return Syscall::ENODEV;
      if ((flags & VMM::MAP_SHARED) && (prot & VMM::PROT_WRITE) && !of->wr) co_return Syscall::EACCES;
      if ((flags & VMM::MAP_SHARED) && !of->wr)
        flags |= VMM::VMA_DENY_WRITE;
      file = of->seeking()->file;
    }

    if (addr != nullptr && !user_range((uintptr_t)addr, length)) {
      if (flags & (VMM::MAP_FIXED | VMM::MAP_FIXED_NOREPLACE)) co_return Syscall::EINVAL;
      addr = nullptr;
    }

    bool collision = false;
    void *p = co_await VMM::mmap(addr, length, prot, flags, file, offset, &collision);
    if (collision) co_return Syscall::EEXIST;
    if (p == VMM::MAP_FAILED) co_return Syscall::EINVAL;
    co_return (uintptr_t)p;
  }
  case Syscall::MUNMAP: {
    // munmap(addr, length)
    auto *addr = (char*)c.rdi;
    uint64_t length = c.rsi;

    if (!user_range((uintptr_t)addr, length)) co_return Syscall::EFAULT;

    if (co_await VMM::munmap(addr, length) != 0) co_return Syscall::EINVAL;
    co_return 0;
  }
  case Syscall::CLONE3: {
    // clone3(cl_args, size)
    auto *cl_args = (char*)c.rdi;
    uint64_t size = c.rsi;

    if (!user_range((uintptr_t)cl_args, size)) co_return Syscall::EFAULT;

    CloneArgs args{};
    if (size < 64 || size > sizeof(args)) co_return Syscall::EINVAL;
    if (!read_user(&args, cl_args, size)) co_return Syscall::EFAULT;

    if (args.exit_signal != 0) co_return Syscall::EINVAL;

    if (args.stack == 0 || args.stack_size == 0) co_return Syscall::EINVAL;
    if (!user_range(args.stack, args.stack_size)) co_return Syscall::EFAULT;
    co_return co_await spawn_thread(t, args.flags, (args.stack + args.stack_size) & ~uintptr_t(15), args.parent_tid, args.child_tid, args.tls);
  }
  case Syscall::CLONE: {
    if (c.rdi & 0xff) co_return Syscall::EINVAL;
    co_return co_await spawn_thread(t, c.rdi, c.rsi, c.rdx, c.r10, c.r8);
  }
  case Syscall::ARCH_PRCTL: {
    switch (c.rdi) {
    case Syscall::ARCH_SET_FS:
      if (c.rsi >= VMM::VA_END) co_return Syscall::EPERM;
      c.fs_base = c.rsi;
      co_return 0;
    case Syscall::ARCH_SET_GS:
      if (c.rsi >= VMM::VA_END) co_return Syscall::EPERM;
      c.gs_base = c.rsi;
      co_return 0;
    case Syscall::ARCH_GET_FS:
      if (!write_user((void*)c.rsi, &c.fs_base, sizeof(uint64_t))) co_return Syscall::EFAULT;
      co_return 0;
    case Syscall::ARCH_GET_GS:
      if (!write_user((void*)c.rsi, &c.gs_base, sizeof(uint64_t))) co_return Syscall::EFAULT;
      co_return 0;
    default:
      co_return Syscall::EINVAL;
    }
  }
  case Syscall::SET_TID_ADDRESS: {
    t->clear_tid_addr = c.rdi;
    co_return t->tid;
  }
  case Syscall::RSEQ:
  case Syscall::SET_ROBUST_LIST: {
    co_return Syscall::ENOSYS;
  }
  case Syscall::OPENAT:
  case Syscall::OPEN: {
    char *path;
    uint64_t flags, mode, dir_fd;
    if (c.rax == Syscall::OPEN) { // open(path, flags, mode)
      dir_fd = Syscall::AT_FDCWD;
      path = (char*)c.rdi;
      flags = c.rsi;
      mode = c.rdx;
    } else { // openat(dirfd, path, flags, mode)
      dir_fd = c.rdi;
      path = (char*)c.rsi;
      flags = c.rdx;
      mode = c.r10;
    }

    if (flags & Syscall::O_CREAT && flags & Syscall::O_DIRECTORY) co_return Syscall::EINVAL;

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes)) co_return error;
    path = pathname->bytes;

    bool read = (flags & 0b11) != Syscall::O_WRONLY;
    bool write = (flags & 0b11) != Syscall::O_RDONLY;

    if(streq(path, "/dev/input0")){
        if((flags & 0b11) != Syscall::O_RDONLY) co_return Syscall::EACCES;
        if(flags & Syscall::O_DIRECTORY) co_return Syscall::ENOTDIR;

        constexpr uint64_t allowed_flags = Syscall::O_NONBLOCK | Syscall::O_CLOEXEC;

        if(flags & ~allowed_flags) co_return Syscall::EINVAL;

        StrongRef<impl::OpenFile> input{new impl::InputFile((flags & Syscall::O_NONBLOCK) != 0)};

        co_return t->process->fd_table.open(input, (flags & Syscall::O_CLOEXEC) != 0);
    }

    if (impl::AudioOpenController::matches_path(path)) {
      if (impl::ac97 == nullptr || !impl::ac97->usable()) co_return Syscall::ENODEV;
      co_return audio0.open_with_flags(t->process->fd_table, flags, impl::ac97);
    }

    StrongRef<Node> dir = t->process->get_cwd();
    if (path[0] != '/' && dir_fd != Syscall::AT_FDCWD) {
      auto file = t->process->fd_table.get(dir_fd);
      if (file == nullptr) co_return Syscall::EBADF;
      if (file->type != impl::SEEKING) co_return Syscall::ENOTDIR;
      dir = file->seeking()->file;
    }

    auto res = co_await impl::fs->find(dir, path, !(flags & Syscall::O_NOFOLLOW));

    if (flags & Syscall::O_CREAT) {
      if (res.error == Syscall::ENOENT) {
        res = co_await impl::fs->create(dir, path, mode);
      } else if (res.error == 0 && flags & Syscall::O_EXCL) co_return Syscall::EEXIST;
    }
    if (res.error) co_return res.error;
    StrongRef<Node> file = res.file;
    if ((flags & Syscall::O_NOFOLLOW) && co_await file->is_symlink()) co_return Syscall::ELOOP;
    if (write && co_await file->is_dir()) co_return Syscall::EISDIR; // can't write to a directory file
    if (flags & Syscall::O_DIRECTORY && !co_await file->is_dir()) co_return Syscall::ENOTDIR; // can't write to a directory file

    if (flags & Syscall::O_TRUNC) co_await VMM::truncate_file(file, 0);

    co_return t->process->fd_table.open(StrongRef<impl::OpenFile>{new impl::SeekingFile(file, read, write,
      flags & Syscall::O_APPEND, flags & Syscall::O_NOATIME)}, flags & Syscall::O_CLOEXEC);
  }
  case Syscall::EVENTFD2: {
    uint64_t flags = c.rsi;
    if (flags & ~(Syscall::EFD_NONBLOCK | Syscall::EFD_CLOEXEC | 1)) co_return Syscall::EINVAL;
    StrongRef<impl::OpenFile> file{new impl::EventFd(uint32_t(c.rdi), flags & 1)};
    if (flags & Syscall::EFD_NONBLOCK)
      file->set_nonblocking(true);
    co_return t->process->fd_table.open(file, flags & Syscall::EFD_CLOEXEC);
  }
  case Syscall::TIMERFD_CREATE: {
    int clock = int(c.rdi);
    uint64_t flags = c.rsi;
    if (clock != 0 && clock != 1 && clock != 7) co_return Syscall::EINVAL;
    if (flags & ~(Syscall::O_NONBLOCK | Syscall::O_CLOEXEC)) co_return Syscall::EINVAL;
    StrongRef<impl::OpenFile> file{new impl::TimerFd(clock)};
    file->set_nonblocking(flags & Syscall::O_NONBLOCK);
    co_return t->process->fd_table.open(file, flags & Syscall::O_CLOEXEC);
  }
  case Syscall::TIMERFD_SETTIME:
  case Syscall::TIMERFD_GETTIME: {
    auto file = t->process->fd_table.get(c.rdi);
    if (file == nullptr) co_return Syscall::EBADF;
    if (file->type != impl::TIMERFD) co_return Syscall::EINVAL;
    auto *timer = static_cast<impl::TimerFd *>(file.operator->());
    impl::KernelItimerspec value;
    if (c.rax == Syscall::TIMERFD_GETTIME) {
      value = timer->get();
      co_return write_user((void *)c.rsi, &value, sizeof(value)) ? 0 : Syscall::EFAULT;
    }
    if (!read_user(&value, (void *)c.rdx, sizeof(value))) co_return Syscall::EFAULT;
    impl::KernelItimerspec old;
    auto error = timer->set(int(c.rsi), value, old);
    if (error) co_return error;
    co_return !c.r10 || write_user((void *)c.r10, &old, sizeof(old)) ? 0 : Syscall::EFAULT;
  }
  case Syscall::EPOLL_CREATE1: {
    uint64_t flags = c.rdi;
    if (flags & ~Syscall::O_CLOEXEC) co_return Syscall::EINVAL;
    StrongRef<impl::OpenFile> epoll{new impl::EPollFile};
    co_return t->process->fd_table.open(epoll, flags & Syscall::O_CLOEXEC);
  }
  case Syscall::EPOLL_CTL: {
    StrongRef<impl::OpenFile>
    epoll_f = t->process->fd_table.get(c.rdi),
    watchFd = t->process->fd_table.get(c.rdx);
    int fd = int(c.rdx);
    impl::EPollFile *epoll = impl::EPollFile::from(epoll_f);
    if (epoll_f == nullptr || watchFd == nullptr) co_return Syscall::EBADF;
    if (epoll == nullptr || epoll_f == watchFd) co_return Syscall::EINVAL;
    impl::EPoll req{};

    switch (c.rsi) {
      case Syscall::EPOLL_CTL_ADD: {
        if (!read_user(&req, (void *)c.r10, sizeof(req))) co_return Syscall::EFAULT;
        co_return epoll->add(fd, watchFd, req);
      }
      case Syscall::EPOLL_CTL_MODIFY: {
        if (!read_user(&req, (void *)c.r10, sizeof(req))) co_return Syscall::EFAULT;
        co_return epoll->modify(fd, watchFd, req);
      }
      case Syscall::EPOLL_CTL_REMOVE: {
        co_return epoll->remove(fd, watchFd);
      }
    }
    co_return Syscall::EINVAL;
  }
  case Syscall::EPOLL_WAIT:
  case Syscall::EPOLL_PWAIT:
  case Syscall::EPOLL_PWAIT2: {
    StrongRef<impl::OpenFile> epoll_f = t->process->fd_table.get(c.rdi);
    impl::EPollFile *epoll = impl::EPollFile::from(epoll_f);
    if (epoll_f == nullptr) co_return Syscall::EBADF;
    if (epoll == nullptr) co_return Syscall::EINVAL;
    if (int32_t(c.rdx) <= 0) co_return Syscall::EINVAL;
    int32_t timeout = int32_t(c.r10);
    uint64_t deadline;
    if (c.rax == Syscall::EPOLL_PWAIT2) {
      deadline = 0;
      if (c.r10) {
        impl::KernelTimespec ts;
        uint64_t ticks;
        if (!read_user(&ts, (void *)c.r10, sizeof(ts))) co_return Syscall::EFAULT;
        if (!impl::timespec_ticks(ts, ticks) || __builtin_add_overflow(rdtsc(), ticks, &deadline))
          co_return Syscall::EINVAL;
      }
      timeout = deadline ? 1 : -1;
    } else deadline = impl::ms_from_now_to_ticks(timeout);
    const int64_t MAX_EVENTS = 64;

    int64_t max_size = std::min<int64_t>(int32_t(c.rdx), MAX_EVENTS);
    impl::EPoll ready_events_results[MAX_EVENTS];
    if (!user_range(c.rsi, max_size * sizeof(impl::EPoll))) co_return Syscall::EFAULT;
    if (c.rax != Syscall::EPOLL_WAIT && c.r8) {
      uint64_t mask;
      if (c.r9 != sizeof(mask)) co_return Syscall::EINVAL;
      if (!read_user(&mask, (void *)c.r8, sizeof(mask))) co_return Syscall::EFAULT;
      LockGuard g{t->process->signal_lock};
      t->saved_wait_mask = t->blocked_signals;
      t->restore_wait_mask = true;
      t->blocked_signals = mask & impl::PCB::BLOCKABLE;
    }
    struct FileWatcher : PollWaiter {
      impl::WaitingThread waiter;
      void wake(uint32_t) override { waiter.wakeup(); }
    } watcher;
    epoll->poll_queue.add(&watcher);
    int64_t ready = 0;
    while (true) {
      watcher.waiter.reset();
      ready = epoll->poll_whos_ready(ready_events_results, max_size);
      if (ready > 0) break;
      else if (timeout == 0 || impl::didDeadlinePass(deadline)) break;
      else if (impl::current_thread_dead() || t->signal_pending()) { ready = Syscall::EINTR; break; }
      else {
        uint64_t check_at = rdtsc() + Sys::tsc_hz / 100;
        co_await watcher.waiter.sleep_until(deadline ? std::min(deadline, check_at) : check_at);
      }
    }
    epoll->poll_queue.remove(&watcher);
    if (ready > 0 && !write_user((void *)c.rsi, ready_events_results, ready * sizeof(impl::EPoll)))
      co_return Syscall::EFAULT;
    co_return ready;
  }
  case Syscall::IOCTL: {
    const uint64_t fd = c.rdi;
    const uint32_t request = static_cast<uint32_t>(c.rsi);
    void *const argument = reinterpret_cast<void *>(c.rdx);

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;
    if (file->type != impl::AUDIO) co_return Syscall::ENOTTY;

    auto *audio = static_cast<impl::AudioFile *>(file.operator->());

    switch (request) {
    case AudioABI::GET_INFO_V1: {
      if (impl::current_thread_dead()) co_return Syscall::ESRCH;
      const AudioABI::Info info = audio->get_info();
      if (!write_user(argument, &info, sizeof(info))) co_return Syscall::EFAULT;
      if (impl::current_thread_dead()) co_return Syscall::ESRCH;
      co_return 0;
    }
    case AudioABI::STOP:
      audio->stop();
      co_return 0;
    default:
      co_return Syscall::ENOTTY;
    }
  }
  case Syscall::DUP3: {
    uint64_t oldFd = c.rdi;
    uint64_t newFd = c.rsi;
    uint64_t flags = c.rdx;

    if (oldFd == newFd) co_return Syscall::EINVAL;
    if (flags & ~Syscall::O_CLOEXEC) co_return Syscall::EINVAL;

    co_return t->process->fd_table.dup(oldFd, newFd, flags & Syscall::O_CLOEXEC);
  }
  case Syscall::PIPE2: {
    uint32_t *pipefd = VA{c.rdi};
    uint64_t flags = c.rsi;

    // we only support cloexec
    if (flags & ~(Syscall::O_CLOEXEC | Syscall::O_NONBLOCK)) co_return Syscall::EINVAL;

    if (!user_range((uintptr_t) pipefd, sizeof(uint32_t)*2)) co_return Syscall::EFAULT;

    auto [readFile, writeFile] = impl::PipeFile::create();
    if (flags & Syscall::O_NONBLOCK) { readFile->set_nonblocking(true); writeFile->set_nonblocking(true); }

    uint32_t fds[2];
    int64_t result = t->process->fd_table.open_pair(readFile, writeFile, flags & Syscall::O_CLOEXEC, fds);
    if (result) co_return result;
    if (!write_user(pipefd, fds, sizeof(fds))) {
      co_await t->process->fd_table.close(fds[0]); co_await t->process->fd_table.close(fds[1]);
      co_return Syscall::EFAULT;
    }
    co_return 0;
  }
  case Syscall::FSTAT:
    co_return co_await statFd(t, c.rdi, reinterpret_cast<void *>(c.rsi));
  case Syscall::NEWFSTATAT: {
    if (!(c.r10 & Syscall::AT_EMPTY_PATH)) co_return Syscall::ENOSYS;

    char first;
    if (!read_user(&first, reinterpret_cast<const void *>(c.rsi), sizeof(first))) {
      co_return Syscall::EFAULT;
    }
    if (first != '\0') co_return Syscall::ENOSYS;

    auto *out = reinterpret_cast<void *>(c.rdx);
    if (c.rdi == Syscall::AT_FDCWD) {
      auto cwd = t->process->get_cwd();
      LinuxStat stat{};
      co_await statNode(cwd.operator->(), stat);
      if (!write_user(out, &stat, sizeof(stat))) co_return Syscall::EFAULT;
      co_return 0;
    }

    co_return co_await statFd(t, c.rdi, out);
  }
  case Syscall::CLOSE: {
    // close(fd)
    uint64_t fd = c.rdi;

    co_return (co_await t->process->fd_table.close(fd)) ? 0 : Syscall::EBADF;
  }
  case Syscall::POLL: {
    struct pollfd {
        int   fd;
        short events;
        short revents;
    };
    struct FileWatcher: PollWaiter {
      impl::WaitingThread* waiter = nullptr;
      void wake(uint32_t) override { waiter->wakeup(); }
    };
    constexpr uint64_t FD_MAX_COUNT = 128;
    uint64_t num_fds = c.rsi; if (num_fds > FD_MAX_COUNT) co_return Syscall::EINVAL;
    int32_t timeout = int32_t(c.rdx); pollfd watch_requests[FD_MAX_COUNT];
    if (num_fds != 0 && !read_user(watch_requests, (void *)c.rdi, num_fds * sizeof(pollfd))) co_return Syscall::EFAULT;
    uint64_t deadline_rtime = impl::ms_from_now_to_ticks(timeout);
    impl::WaitingThread waiter; FileWatcher watechers[FD_MAX_COUNT]; StrongRef<impl::OpenFile> watched_files[FD_MAX_COUNT];

    for (uint64_t i = 0; i < num_fds; i++) {
      if (watch_requests[i].fd < 0) continue;
      else watched_files[i] = t->process->fd_table.get(watch_requests[i].fd);
      if (watched_files[i] == nullptr) continue;
      else watechers[i].waiter = &waiter;
      watched_files[i]->poll_queue.add(&watechers[i]);
    }
    int64_t done = 0;
    while (true) {
      waiter.reset(); done = 0;
      for (uint64_t i = 0; i < num_fds; i++) {
        pollfd &req = watch_requests[i]; req.revents = 0;
        if (req.fd < 0) continue;
        else if (watched_files[i] == nullptr) req.revents = Poll::NVAL;
        else {
          uint32_t requested = uint16_t(req.events) | Poll::ERR | Poll::HUP;
          uint32_t ready = watched_files[i]->poll_mask();
          req.revents = short(ready & requested);
        }
        if (req.revents != 0) done ++;
      }
      if (done > 0) break;
      else if (timeout == 0 || impl::didDeadlinePass(deadline_rtime)) break;
      else if (impl::current_thread_dead() || t->signal_pending()) { done = Syscall::EINTR; break; }
      else {
        uint64_t check_at = rdtsc() + Sys::tsc_hz / 100;
        co_await waiter.sleep_until(deadline_rtime ? std::min(deadline_rtime, check_at) : check_at);
      }
    }
    for (uint64_t i = 0; i < num_fds; i++) { if (watched_files[i] != nullptr) watched_files[i]->poll_queue.remove(&watechers[i]); }
    bool status = write_user((void *)c.rdi, watch_requests, (num_fds * sizeof(pollfd)));
    if (num_fds != 0 && done >= 0 && !status) co_return Syscall::EFAULT;
    else co_return done;
  }
  case Syscall::LSEEK: {
    // lseek(fd, offset, whence)
    uint64_t fd = c.rdi;
    auto offset = (int64_t) c.rsi;
    uint64_t whence = c.rdx;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;
    if (file->type == impl::PIPE) co_return Syscall::ESPIPE;
    if (file->type != impl::SEEKING) co_return Syscall::EBADF;

    co_return co_await file->seeking()->seek(offset, whence);
  }
  case Syscall::GETPID: { co_return t->process->pid; }
  case Syscall::GETCWD:
    co_return co_await getcwd(t, (char*)c.rdi, c.rsi);
  case Syscall::CHDIR: {
    auto *path = (char*)c.rdi;

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes)) co_return error;
    path = pathname->bytes;

    auto res = co_await impl::fs->find(t->process->get_cwd(), path);
    if (res.error) co_return res.error;

    if (!co_await res.file->is_dir()) co_return Syscall::ENOTDIR;

    t->process->set_cwd(res.file);

    co_return 0;
  }
  case Syscall::GETPPID: { co_return t->process->ppid; }
  case Syscall::GETTID: { co_return t->tid; }
  case Syscall::WAIT4: {
    // wait4(pid, status, options, rusage)
    int64_t pid = (int64_t) c.rdi;
    auto *status = (int32_t*) c.rsi;
    uint64_t options = c.rdx;
    auto *rusage = (char*) c.r10;

    if (options != 0 || pid <= 0) co_return Syscall::EINVAL; // we don't support any of these :p

    if (status && !user_range((uintptr_t)status, sizeof(int32_t))) co_return Syscall::EFAULT;
    if (rusage && !user_range((uintptr_t)rusage, Syscall::RUSAGE_STRUCT_SIZE)) co_return Syscall::EFAULT;

    bool found = false;
    uint64_t code = co_await t->process->wait_child(pid, found);
    if (!found) co_return Syscall::ECHILD;
    if (t->zombie) co_return 0; // exec stopped us while we waited: the buffers are no longer ours

    int32_t result = code;
    if (status && !write_user(status, &result, sizeof(result))) co_return Syscall::EFAULT;
    char usage[Syscall::RUSAGE_STRUCT_SIZE]{};
    if (rusage && !write_user(rusage, usage, sizeof(usage))) co_return Syscall::EFAULT;
    co_return pid;
  }
  case Syscall::REBOOT: {
    // reboot(magic, magic2, cmd, arg)
    shutdown(true);
    co_return 0;
  }
  case Syscall::FORK: {
    // fork()
    co_return (co_await t->process->fork(t->context))->pid;
  }
  case Syscall::EXECVEAT:
  case Syscall::EXECVE: {
    uint64_t dir_fd;
    char *path;
    uintptr_t argv, envp;
    uint64_t flags;
    if (c.rax == Syscall::EXECVE) { // execve(path, argv, envp)
      dir_fd = Syscall::AT_FDCWD;
      path = (char*)c.rdi;
      argv = c.rsi;
      envp = c.rdx;
      flags = 0;
    } else { // execveat(dirfd, path, argv, envp, flags)
      dir_fd = c.rdi;
      path = (char*)c.rsi;
      argv = c.rdx;
      envp = c.r10;
      flags = c.r8;
    }

    if (flags & ~Syscall::AT_SYMLINK_NOFOLLOW) co_return Syscall::EINVAL; // we don't support AT_EMPTY_PATH

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes)) co_return error;
    path = pathname->bytes;

    StrongRef<Node> dir = t->process->get_cwd();
    if (path[0] != '/' && dir_fd != Syscall::AT_FDCWD) {
      auto file = t->process->fd_table.get(dir_fd);
      if (file == nullptr) co_return Syscall::EBADF;
      if (file->type != impl::SEEKING) co_return Syscall::ENOTDIR;
      dir = file->seeking()->file;
    }

    auto res = co_await impl::fs->find(dir, path, !(flags & Syscall::AT_SYMLINK_NOFOLLOW));
    if (res.error) co_return res.error;
    if (!co_await res.file->is_file()) co_return Syscall::EACCES;

    uint64_t budget = impl::PROCESS_STACK_SIZE;
    int64_t copy_error = Syscall::EFAULT;
    char **kargv = copy_strings(argv, budget, copy_error);
    if (kargv == nullptr) co_return copy_error;
    char **kenvp = copy_strings(envp, budget, copy_error);
    if (kenvp == nullptr) {
      impl::free_strings(kargv);
      co_return copy_error;
    }

    // Linux's executed name for a path relative to an explicit directory fd.
    // Keep the lookup path above unchanged; this name is only for AT_EXECFN.
    struct ExecName { char bytes[PATH_MAX + 32]; };
    UniqueRef<ExecName> execname;
    if (path[0] != '/' && dir_fd != Syscall::AT_FDCWD) {
      execname = UniqueRef<ExecName>{new ExecName};
      char *out = execname->bytes;
      constexpr char prefix[] = "/dev/fd/";
      memcpy(out, prefix, sizeof(prefix) - 1);
      out += sizeof(prefix) - 1;
      char digits[20];
      unsigned n = 0;
      do {
        digits[n++] = '0' + dir_fd % 10;
        dir_fd /= 10;
      } while (dir_fd);
      while (n) *out++ = digits[--n];
      *out++ = '/';
      memcpy(out, path, strlen(path) + 1);
      path = execname->bytes;
    }

    co_return co_await t->process->exec(t, res.file, path, kargv, kenvp);
  }
  case Syscall::MPROTECT: {
    const uintptr_t addr = c.rdi;
    const uint64_t length = c.rsi;
    const int prot = static_cast<int>(c.rdx);

    if (addr % FRAME_SIZE != 0) co_return Syscall::EINVAL;
    if (length == 0) co_return 0;
    if (prot & ~(VMM::PROT_READ | VMM::PROT_WRITE | VMM::PROT_EXEC))
    co_return Syscall::EINVAL;
    co_return co_await VMM::mprotect(c.rdi, c.rsi, static_cast<int>(c.rdx));
  }
  default:
    co_return Syscall::ENOSYS;
  }
}

async<void> finish_syscall(StrongRef<TCB> t, sync<uint64_t> call) {
  t->context.rax = co_await call;
  if (!t->zombie) impl::thread_queue.add(t);
}

} // namespace

// I know it's odd, but it's just where all my helper functions are >.<
sync<void> TCB::clear_tid() {
  uintptr_t addr = std::exchange(clear_tid_addr, 0);

  if (!addr || !store_tid(addr, 0) || addr % sizeof(uint32_t)) co_return;
  auto mapping = co_await process->as->vma_list_lock;
  if (VMM::vma_alive(process->as.operator->())) futex_wake(futex_key(this, addr, false), 1);
}

void TCB::interrupt_wait() {
  LockGuard g{SignalWait::lock};
  for (auto **p = &SignalWait::head; *p;) {
    if ((*p)->waiting.current_thread == this) SignalWait::complete(p, Syscall::EINTR);
    else p = &(*p)->next;
  }
}

bool TCB::signal_pending() {
  LockGuard g{process->signal_lock};
  if (process->alarm_deadline && rdtsc() >= process->alarm_deadline) {
    process->alarm_deadline = 0;
    if (!process->ignores(14))
      PCB::queue_signal(process->pending, process->signal_source, process->signal_rt_queue, 14, {0, PCB::SI_KERNEL});
  }
  uint64_t ready = (process->pending | thread_pending) & ~blocked_signals;
  while (ready) {
    int sig = __builtin_ctzll(ready) + 1;
    uint64_t bit = PCB::sig_bit(sig);
    if (!process->ignores(sig)) {
      // this thread claims a process signal, so only one waiting thread is
      // interrupted for it; a queued real-time instance stays with the process
      if (!(thread_pending & bit) && (process->pending & bit)) {
        PCB::SigSource source = process->signal_source[sig];
        process->pending &= ~bit;
        if (process->signal_rt_queue.take(sig, process->signal_source[sig])) process->pending |= bit;
        PCB::queue_signal(thread_pending, thread_source, thread_rt_queue, sig, source);
      }
      return true;
    }
    ready &= ~bit;
  }
  return false;
}

void Syscall::init_core() {
  Msr::IA32_LSTAR().write(uint64_t(syscallHandler_));
  Msr::IA32_STAR().write((SYSRET_BASE << 48) |
                         (uint64_t(GDT::KERNEL_CS) << 32));
  Msr::I32_FMASK().write(ENTRY_FLAGS_MASK);
  IDT::interrupt(KILL_VECTOR, uintptr_t(killHandler_));
}

extern "C" [[noreturn]] void syscallHandler() {
  using namespace impl;
  CCB *ccb = CCB::current();
  TCB *raw = ccb->current_thread;
  ASSERT(raw != nullptr);

  bool resume_user = false;
  {
    // All owners must leave scope before resume/bounce abandons this stack.
    StrongRef<TCB> hold{raw->self};
    sync<uint64_t> call = dispatch(raw);

    if (call.await_ready()) {
      raw->context.rax = uint64_t(call.await_resume());
      resume_user = !raw->zombie;
      if (!resume_user) {
        ccb->current_thread = nullptr;
        drop_to_kernel_cr3();
      }
    } else {
      ccb->current_thread = nullptr;
      if (raw->zombie) drop_to_kernel_cr3();
      finish_syscall(hold, std::move(call));
    }
  }

  if (resume_user) raw->resume();
  bounce_to_yield_();
}
