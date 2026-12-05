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
#include "filesystem/vfs.h"
#include "lib/print.h"
#include "filesystem/vfs.h"
#include "io/devices.h"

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

constexpr uint64_t PATH_MAX = 4096;

struct Path { char bytes[PATH_MAX]; };
int64_t copy_path(const char *path, char *out, bool allow_empty = false) {
  for (uint64_t i = 0; i < PATH_MAX; i++) {
    uintptr_t addr = (uintptr_t)path + i;

    if (!read_user(out + i, (void*)addr, 1)) return Syscall::EFAULT;
    if (out[i] == '\0') return i == 0 && !allow_empty ? Syscall::ENOENT : 0;
  }

  return Syscall::ENAMETOOLONG;
}

struct LinuxStat {
  uint64_t dev, ino, nlink;
  uint32_t mode, uid, gid, padding;
  uint64_t rdev;
  int64_t size, blksize, blocks;
  int64_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
  int64_t reserved[3];
};

struct LinuxStatxTime {
  int64_t seconds;
  uint32_t nanoseconds;
  int32_t reserved;
};

struct LinuxStatx {
  uint32_t mask, blksize;
  uint64_t attributes;
  uint32_t nlink, uid, gid;
  uint16_t mode, padding;
  uint64_t ino, size, blocks, attributes_mask;
  LinuxStatxTime atime, btime, ctime, mtime;
  uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
  uint64_t reserved[14];
};

static_assert(sizeof(LinuxStat) == 144 && offsetof(LinuxStat, atime) == 72);
static_assert(sizeof(LinuxStatx) == 256 && offsetof(LinuxStatx, atime) == 64);

int64_t copy_stat(void *buf, const impl::FileStat &stat) {
  LinuxStat result{};
  result.dev = stat.dev;
  result.ino = stat.ino;
  result.nlink = stat.nlink;
  result.mode = stat.mode;
  result.uid = stat.uid;
  result.gid = stat.gid;
  result.rdev = stat.rdev;
  result.size = stat.size;
  result.blksize = stat.blksize;
  result.blocks = stat.blocks;
  result.atime = stat.atime;
  result.mtime = stat.mtime;
  result.ctime = stat.ctime;
  if (!write_user(buf, &result, sizeof(result))) return Syscall::EFAULT;
  return 0;
}

int64_t copy_statx(void *buf, const impl::FileStat &stat) {
  LinuxStatx result{};
  result.mask = 0x7ff;
  result.blksize = stat.blksize;
  result.nlink = stat.nlink;
  result.uid = stat.uid;
  result.gid = stat.gid;
  result.mode = stat.mode;
  result.ino = stat.ino;
  result.size = stat.size;
  result.blocks = stat.blocks;
  result.atime.seconds = stat.atime;
  result.mtime.seconds = stat.mtime;
  result.ctime.seconds = stat.ctime;
  result.rdev_major = ((stat.rdev >> 8) & 0xfff) | ((stat.rdev >> 32) & 0xfffff000);
  result.rdev_minor = (stat.rdev & 0xff) | ((stat.rdev >> 12) & 0xffffff00);
  result.dev_major = ((stat.dev >> 8) & 0xfff) | ((stat.dev >> 32) & 0xfffff000);
  result.dev_minor = (stat.dev & 0xff) | ((stat.dev >> 12) & 0xffffff00);
  if (!write_user(buf, &result, sizeof(result))) return Syscall::EFAULT;
  return 0;
}

sync<int64_t> lookup_path(TCB *t, int32_t dirfd, const char *path, uint32_t how, vfs::Lookup &found) {
  UniqueRef<Path> kernel_path{new Path};
  bool allow_empty = how & vfs::EMPTY_PATH;
  if (path == nullptr && allow_empty) {
    kernel_path->bytes[0] = '\0';
  } else if (int64_t error = copy_path(path, kernel_path->bytes, allow_empty)) {
    co_return error;
  }
  co_return co_await vfs::resolve(t->process.operator->(), dirfd, kernel_path->bytes, how, found);
}

sync<int64_t> stat_path(TCB *t, int32_t dirfd, const char *path, uint32_t flags, void *buf, bool extended) {
  uint32_t allowed = Syscall::AT_SYMLINK_NOFOLLOW | Syscall::AT_NO_AUTOMOUNT | Syscall::AT_EMPTY_PATH;
  if (extended) {
    if ((flags & Syscall::AT_STATX_SYNC_TYPE) == Syscall::AT_STATX_SYNC_TYPE) co_return Syscall::EINVAL;
    allowed |= Syscall::AT_STATX_SYNC_TYPE;
  }
  if (flags & ~allowed) co_return Syscall::EINVAL;
  uint32_t how = 0;
  if (!(flags & Syscall::AT_SYMLINK_NOFOLLOW)) how |= vfs::FOLLOW;
  if (flags & Syscall::AT_EMPTY_PATH) how |= vfs::EMPTY_PATH;
  vfs::Lookup found{};
  if (int64_t error = co_await lookup_path(t, dirfd, path, how, found)) co_return error;
  impl::FileStat stat{};
  int64_t error;
  if (found.file != nullptr) error = co_await found.file->stat(stat);
  else error = co_await vfs::stat(found.found, stat);
  if (error) co_return error;
  if (extended) co_return copy_statx(buf, stat);
  co_return copy_stat(buf, stat);
}

sync<int64_t> read_link(TCB *t, int32_t dirfd, const char *path, char *buf, int32_t size, bool at) {
  if (size <= 0) co_return Syscall::EINVAL;
  if (path == nullptr) co_return Syscall::EFAULT;
  uint32_t how = 0;
  if (at && dirfd != int32_t(Syscall::AT_FDCWD)) how = vfs::EMPTY_PATH;
  vfs::Lookup found{};
  if (int64_t error = co_await lookup_path(t, dirfd, path, how, found)) co_return error;
  if (found.file != nullptr && !co_await vfs::is_symlink(found.found)) co_return Syscall::ENOENT;
  UniqueRef<Path> target{new Path};
  int64_t length = co_await vfs::readlink(found.found, target->bytes, sizeof(target->bytes));
  if (length < 0) co_return length;
  if (length > size) length = size;
  if (!write_user(buf, target->bytes, length)) co_return Syscall::EFAULT;
  co_return length;
}

sync<int64_t> access_path(TCB *t, int32_t dirfd, const char *path, uint32_t mode, uint32_t flags) {
  if (mode & ~7u) co_return Syscall::EINVAL;
  if (flags & ~(Syscall::AT_EACCESS | Syscall::AT_SYMLINK_NOFOLLOW | Syscall::AT_EMPTY_PATH)) co_return Syscall::EINVAL;
  uint32_t how = (flags & Syscall::AT_SYMLINK_NOFOLLOW ? 0 : vfs::FOLLOW) | (flags & Syscall::AT_EMPTY_PATH ? vfs::EMPTY_PATH : 0);
  vfs::Lookup found{};
  if (int64_t error = co_await lookup_path(t, dirfd, path, how, found)) co_return error;
  if (mode & 1) {
    impl::FileStat stat{};
    if (int64_t error = co_await vfs::stat(found.found, stat)) co_return error;
    if ((stat.mode & Syscall::S_IFMT) != Syscall::S_IFDIR && !(stat.mode & 0111)) co_return Syscall::EACCES;
  }
  co_return 0;
}
sync<int64_t> make_directory(TCB *t, int32_t dirfd, const char *path, uint32_t mode) {
  UniqueRef<vfs::Lookup> found{new vfs::Lookup};
  vfs::Lookup &lookup = *found.operator->();
  int64_t error = co_await lookup_path(t, dirfd, path, 0, lookup);
  if (error == 0) co_return Syscall::EEXIST;
  if (error != Syscall::ENOENT || lookup.parent.empty()) co_return error;
  if (lookup.parent.node == nullptr) co_return Syscall::EACCES;
  auto made = co_await impl::fs->create(lookup.parent.node, lookup.name, mode & 07777, Ext2Inode::Directory, true);
  co_return made.error;
}

sync<int64_t> remove_path(TCB *t, int32_t dirfd, const char *path, bool directory) {
  UniqueRef<vfs::Lookup> found{new vfs::Lookup};
  vfs::Lookup &lookup = *found.operator->();
  if (int64_t error = co_await lookup_path(t, dirfd, path, 0, lookup)) co_return error;

  const char *name = lookup.name;
  bool dot = name[0] == '.' && name[1] == '\0';
  bool dotdot = name[0] == '.' && name[1] == '.' && name[2] == '\0';
  if (directory) {
    if (name[0] == '\0') co_return Syscall::EBUSY;
    if (dot) co_return Syscall::EINVAL;
    if (dotdot) co_return Syscall::ENOTEMPTY;
  } else if (name[0] == '\0' || dot || dotdot) {
    co_return Syscall::EISDIR;
  }
  if (lookup.found.pseudo != nullptr) {
    co_return lookup.found.pseudo->parent == nullptr ? Syscall::EBUSY : Syscall::EACCES;
  }
  if (lookup.parent.node == nullptr) co_return Syscall::EACCES;
  co_return co_await impl::fs->remove(lookup.parent.node, name, directory);
}

sync<int64_t> rename_path(TCB *t, int32_t old_dirfd, const char *old_path, int32_t new_dirfd, const char *new_path, uint64_t flags) {
  if (flags & ~Syscall::RENAME_NOREPLACE) co_return Syscall::EINVAL;
  UniqueRef<vfs::Lookup> from_ref{new vfs::Lookup}, to_ref{new vfs::Lookup};
  vfs::Lookup &from = *from_ref.operator->();
  vfs::Lookup &to = *to_ref.operator->();
  if (int64_t error = co_await lookup_path(t, old_dirfd, old_path, 0, from)) co_return error;
  int64_t to_error = co_await lookup_path(t, new_dirfd, new_path, 0, to);
  if (to_error != 0 && (to_error != Syscall::ENOENT || to.parent.empty())) co_return to_error;

  for (const char *name : {(const char *)from.name, (const char *)to.name}) {
    bool dot = name[0] == '.' && name[1] == '\0';
    bool dotdot = name[0] == '.' && name[1] == '.' && name[2] == '\0';
    if (name[0] == '\0' || dot || dotdot) co_return Syscall::EBUSY;
  }
  if (from.found.pseudo != nullptr || to.found.pseudo != nullptr ||
      from.parent.node == nullptr || to.parent.node == nullptr) co_return Syscall::EXDEV;
  if (to.must_be_dir && !co_await vfs::is_dir(from.found)) co_return Syscall::ENOTDIR;

  co_return co_await impl::fs->rename(from.parent.node, from.name, to.parent.node, to.name, flags & Syscall::RENAME_NOREPLACE);
}

struct LinuxStatfs {
  int64_t type, bsize, blocks, bfree, bavail, files, ffree;
  int32_t fsid[2];
  int64_t namelen, frsize, flags, spare[4];
};
static_assert(sizeof(LinuxStatfs) == 120);

constexpr int64_t EXT2_SUPER_MAGIC = 0xEF53;
constexpr int64_t PROC_SUPER_MAGIC = 0x9fa0;
constexpr int64_t TMPFS_MAGIC = 0x01021994;
constexpr int64_t PIPEFS_MAGIC = 0x50495045;

sync<int64_t> statfs_of(const vfs::Location &at, void *buf) {
  LinuxStatfs out{};
  out.namelen = vfs::NAME_MAX;
  out.bsize = out.frsize = FRAME_SIZE;
  if (at.node != nullptr) {
    auto usage = co_await impl::fs->usage();
    out.type = EXT2_SUPER_MAGIC;
    out.bsize = out.frsize = usage.block_size;
    out.blocks = usage.blocks;
    out.bfree = usage.free_blocks;
    out.bavail = usage.available_blocks;
    out.files = usage.inodes;
    out.ffree = usage.free_inodes;
    out.fsid[0] = 1;
  } else if (at.pseudo != nullptr) {
    const vfs::PseudoNode *top = at.pseudo.operator->();
    while (top->parent != nullptr) top = top->parent;
    out.type = top == vfs::proc() ? PROC_SUPER_MAGIC : TMPFS_MAGIC;
    out.fsid[0] = vfs::PSEUDO_DEV;
  } else {
    out.type = PIPEFS_MAGIC;
  }
  if (!write_user(buf, &out, sizeof(out))) co_return Syscall::EFAULT;
  co_return 0;
}

sync<int64_t> truncate_path(TCB *t, const char *path, int64_t length) {
  if (length < 0) co_return Syscall::EINVAL;
  vfs::Lookup found{};
  if (int64_t error = co_await lookup_path(t, int32_t(Syscall::AT_FDCWD), path, vfs::FOLLOW, found)) co_return error;
  if (co_await vfs::is_dir(found.found)) co_return Syscall::EISDIR;
  if (!co_await vfs::is_file(found.found)) co_return Syscall::EINVAL;
  if (uint64_t(length) > UINT32_MAX) co_return Syscall::EFBIG;
  co_await VMM::truncate_file(found.found.node, uint32_t(length));
  co_return 0;
}

int64_t getrandom_user(char *buf, uint64_t len, uint64_t flags) {
  constexpr uint64_t ALLOWED = Syscall::GRND_NONBLOCK | Syscall::GRND_RANDOM | Syscall::GRND_INSECURE;
  if (flags & ~ALLOWED) return Syscall::EINVAL;
  if ((flags & Syscall::GRND_RANDOM) && (flags & Syscall::GRND_INSECURE)) return Syscall::EINVAL;
  len = std::min<uint64_t>(len, 0x1ffffff);
  if (len != 0 && !user_range(uintptr_t(buf), len)) return Syscall::EFAULT;
  char chunk[256];
  uint64_t total = 0;
  while (total < len) {
    uint64_t n = std::min<uint64_t>(sizeof(chunk), len - total);
    devices::random_bytes(chunk, n);
    uint64_t left = VMM::copy_user_(buf + total, chunk, n);
    total += n - left;
    if (left != 0) return total ? int64_t(total) : Syscall::EFAULT;
  }
  return total;
}

sync<int64_t> pread_user(impl::OpenFile *file, char *buf, uint64_t len, int64_t offset) {
  if (offset < 0) co_return Syscall::EINVAL;
  len = std::min<uint64_t>(len, 0x7ffff000);
  len = std::min<uint64_t>(len, INT64_MAX - offset);
  if (len != 0 && !user_range(uintptr_t(buf), len)) co_return Syscall::EFAULT;
  char bounce[FRAME_SIZE];
  uint64_t total = 0;
  do {
    uint64_t chunk = std::min<uint64_t>(sizeof(bounce), len - total);
    int64_t count = co_await file->pread(bounce, chunk, offset + total);
    if (count <= 0) {
      if (total != 0) co_return total;
      co_return count;
    }
    uint64_t left = VMM::copy_user_(buf + total, bounce, count);
    total += count - left;
    if (left != 0) {
      if (total != 0) co_return total;
      co_return Syscall::EFAULT;
    }
    if (uint64_t(count) < chunk) break;
  } while (total < len && !impl::current_thread_dead());
  co_return total;
}

// Keep 4 KiB out of suspended dispatch frames
sync<uint64_t> getcwd(TCB *t, char *buf, uint64_t size) {
  if (size == 0) co_return Syscall::ERANGE;
  UniqueRef<Path> path{new Path};
  int64_t len = co_await vfs::path_of(t->process->get_cwd(), path->bytes, PATH_MAX);
  if (len < 0) co_return len;
  if (size < uint64_t(len) + 1) co_return Syscall::ERANGE;
  if (!write_user(buf, path->bytes, len + 1)) co_return Syscall::EFAULT;
  co_return len + 1;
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

struct Flock {
  int16_t type;
  int16_t whence;
  int64_t start;
  int64_t len;
  int32_t pid;
};
static_assert(sizeof(Flock) == 32);

int64_t fcntl_lock(impl::OpenFile *file, uint64_t cmd, uintptr_t arg) {
  Flock lock;
  if (!read_user(&lock, (void*)arg, sizeof(lock))) return Syscall::EFAULT;
  if (lock.type != Syscall::F_RDLCK && lock.type != Syscall::F_WRLCK && lock.type != Syscall::F_UNLCK)
    return Syscall::EINVAL;
  if (lock.whence != int16_t(Syscall::SEEK_SET) && lock.whence != int16_t(Syscall::SEEK_CUR) &&
      lock.whence != int16_t(Syscall::SEEK_END))
    return Syscall::EINVAL;
  bool ofd = cmd == Syscall::F_OFD_GETLK || cmd == Syscall::F_OFD_SETLK || cmd == Syscall::F_OFD_SETLKW;
  if (ofd && lock.pid != 0) return Syscall::EINVAL;

  if (cmd == Syscall::F_GETLK || cmd == Syscall::F_OFD_GETLK) {
    lock.type = Syscall::F_UNLCK;
    return write_user((void*)arg, &lock, sizeof(lock)) ? 0 : Syscall::EFAULT;
  }
  if (lock.type == Syscall::F_RDLCK && !file->rd) return Syscall::EBADF;
  if (lock.type == Syscall::F_WRLCK && !file->wr) return Syscall::EBADF;
  return 0;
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
  case Syscall::STAT:
    co_return co_await stat_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, 0, (void *)c.rsi, false);
  case Syscall::LSTAT:
    co_return co_await stat_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi,
      Syscall::AT_SYMLINK_NOFOLLOW, (void *)c.rsi, false);
  case Syscall::FSTAT: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr) co_return Syscall::EBADF;
    impl::FileStat stat{};
    if (int64_t error = co_await file->stat(stat)) co_return error;
    co_return copy_stat((void *)c.rsi, stat);
  }
  case Syscall::NEWFSTATAT:
    co_return co_await stat_path(t, c.rdi, (const char *)c.rsi, c.r10, (void *)c.rdx, false);
  case Syscall::STATX:
    if (uint32_t(c.r10) & 0x80000000u) co_return Syscall::EINVAL;
    co_return co_await stat_path(t, c.rdi, (const char *)c.rsi, c.rdx, (void *)c.r8, true);
  case Syscall::ACCESS:
    co_return co_await access_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, c.rsi, 0);
  case Syscall::FACCESSAT:
    co_return co_await access_path(t, int32_t(c.rdi), (const char *)c.rsi, c.rdx, 0);
  case Syscall::FACCESSAT2:
    co_return co_await access_path(t, int32_t(c.rdi), (const char *)c.rsi, c.rdx, c.r10);
  case Syscall::STATFS: {
    vfs::Lookup found{};
    if (int64_t error = co_await lookup_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, vfs::FOLLOW, found))
      co_return error;
    co_return co_await statfs_of(found.found, (void *)c.rsi);
  }
  case Syscall::FSTATFS: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr) co_return Syscall::EBADF;
    co_return co_await statfs_of(vfs::Location{file->node(), file->pseudo()}, (void *)c.rsi);
  }
  case Syscall::TRUNCATE:
    co_return co_await truncate_path(t, (const char *)c.rdi, int64_t(c.rsi));
  case Syscall::FCHDIR: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr) co_return Syscall::EBADF;
    vfs::Location at{file->node(), file->pseudo()};
    if (at.empty() || !co_await vfs::is_dir(at)) co_return Syscall::ENOTDIR;
    t->process->set_cwd(at);
    co_return 0;
  }
  case Syscall::FLOCK: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr) co_return Syscall::EBADF;
    uint64_t op = c.rsi & ~Syscall::LOCK_NB;
    if (op != Syscall::LOCK_SH && op != Syscall::LOCK_EX && op != Syscall::LOCK_UN) co_return Syscall::EINVAL;
    co_return 0;
  }
  case Syscall::READLINK:
    co_return co_await read_link(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, (char *)c.rsi, c.rdx, false);
  case Syscall::READLINKAT:
    co_return co_await read_link(t, c.rdi, (const char *)c.rsi, (char *)c.rdx, c.r10, true);
  case Syscall::MKDIR:
    co_return co_await make_directory(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, c.rsi);
  case Syscall::MKDIRAT:
    co_return co_await make_directory(t, int32_t(c.rdi), (const char *)c.rsi, c.rdx);
  case Syscall::GETRANDOM:
    co_return getrandom_user((char *)c.rdi, c.rsi, c.rdx);
  case Syscall::RENAME:
    co_return co_await rename_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi,
                                   int32_t(Syscall::AT_FDCWD), (const char *)c.rsi, 0);
  case Syscall::RENAMEAT:
  case Syscall::RENAMEAT2:
    co_return co_await rename_path(t, int32_t(c.rdi), (const char *)c.rsi, int32_t(c.rdx), (const char *)c.r10,
                                   c.rax == Syscall::RENAMEAT2 ? c.r8 : 0);
  case Syscall::UNLINK:
    co_return co_await remove_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, false);
  case Syscall::RMDIR:
    co_return co_await remove_path(t, int32_t(Syscall::AT_FDCWD), (const char *)c.rdi, true);
  case Syscall::UNLINKAT:
    if (c.rdx & ~Syscall::AT_REMOVEDIR) co_return Syscall::EINVAL;
    co_return co_await remove_path(t, int32_t(c.rdi), (const char *)c.rsi, c.rdx & Syscall::AT_REMOVEDIR);
  case Syscall::PREAD64: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr || !file->rd) co_return Syscall::EBADF;
    co_return co_await pread_user(file.operator->(), (char *)c.rsi, c.rdx, c.r10);
  }
  case Syscall::GETDENTS64: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr || (file->get_fl() & Syscall::O_PATH)) co_return Syscall::EBADF;
    co_return co_await file->getdents((char *)c.rsi, std::min<uint32_t>(c.rdx, INT32_MAX));
  }
  case Syscall::FSYNC:
  case Syscall::FTRUNCATE: {
    auto file = t->process->fd_table.get(uint32_t(c.rdi));
    if (file == nullptr || (file->get_fl() & Syscall::O_PATH)) co_return Syscall::EBADF;
    if (c.rax == Syscall::FSYNC) co_return co_await file->fsync();
    if (int64_t(c.rsi) < 0) co_return Syscall::EINVAL;
    co_return co_await file->truncate(c.rsi);
  }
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

    co_return co_await file->read_user(buf, len);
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

    co_return co_await file->write_user(buf, len);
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
      int64_t written = co_await file->write_user(buf, entry.len);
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

    if (addr != nullptr && !user_range((uintptr_t)addr, length)) {
      if (flags & (VMM::MAP_FIXED | VMM::MAP_FIXED_NOREPLACE)) co_return Syscall::EINVAL;
      addr = nullptr;
    }

    if (!(flags & VMM::MAP_ANONYMOUS)) {
      auto of = t->process->fd_table.get(fd);
      if (of == nullptr) co_return Syscall::EBADF;
      if (!of->rd) co_return Syscall::EACCES;
      co_return co_await of->mmap(addr, length, prot, flags, offset);
    }

    bool collision = false;
    void *p = co_await VMM::mmap(addr, length, prot, flags, StrongRef<Node>{}, offset, &collision);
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

    if (flags & Syscall::O_PATH) {
      flags &= Syscall::O_PATH | Syscall::O_CLOEXEC | Syscall::O_DIRECTORY | Syscall::O_NOFOLLOW;
    }
    if (flags & Syscall::O_CREAT && flags & Syscall::O_DIRECTORY) co_return Syscall::EINVAL;

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes)) co_return error;
    path = pathname->bytes;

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

    UniqueRef<vfs::Lookup> found{new vfs::Lookup};
    vfs::Lookup &lookup = *found.operator->();
    bool create = flags & Syscall::O_CREAT;
    bool exclusive = create && (flags & Syscall::O_EXCL);
    uint32_t follow = (flags & Syscall::O_NOFOLLOW) || exclusive ? 0 : vfs::FOLLOW;
    int64_t error = co_await vfs::resolve(t->process.operator->(), dir_fd, path, follow, lookup);

    if (create) {
      if (error == 0 && exclusive) co_return Syscall::EEXIST;
      if (error == Syscall::ENOENT && !lookup.parent.empty()) {
        if (lookup.must_be_dir) co_return Syscall::EISDIR;
        if (lookup.parent.node == nullptr) co_return Syscall::EACCES;
        auto made = co_await impl::fs->create(lookup.parent.node, lookup.name, mode, Ext2Inode::File, exclusive);
        if (made.error) co_return made.error;
        lookup.found = vfs::Location{made.file, {}};
        error = 0;
      }
    }
    if (error) co_return error;
    if ((flags & Syscall::O_NOFOLLOW) && !(flags & Syscall::O_PATH) &&
        co_await vfs::is_symlink(lookup.found)) co_return Syscall::ELOOP;

    StrongRef<impl::OpenFile> file{};
    if (int64_t e = co_await vfs::open(lookup.found, flags, file)) co_return e;
    co_return t->process->fd_table.open(file, flags & Syscall::O_CLOEXEC);
  }
  case Syscall::DUP:
    co_return t->process->fd_table.dup_min(c.rdi, 0, false);
  case Syscall::DUP2: {
    uint64_t oldFd = c.rdi;
    uint64_t newFd = c.rsi;
    if (oldFd == newFd) co_return t->process->fd_table.get(oldFd) == nullptr ? Syscall::EBADF : int64_t(newFd);
    co_return t->process->fd_table.dup(oldFd, newFd, false);
  }
  case Syscall::FCNTL: {
    uint64_t fd = c.rdi;
    uint64_t cmd = uint32_t(c.rsi);
    uint64_t arg = c.rdx;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;

    if ((file->get_fl() & Syscall::O_PATH) && cmd != Syscall::F_DUPFD &&
        cmd != Syscall::F_DUPFD_CLOEXEC && cmd != Syscall::F_GETFD &&
        cmd != Syscall::F_SETFD && cmd != Syscall::F_GETFL) co_return Syscall::EBADF;
    switch (cmd) {
    case Syscall::F_DUPFD:
    case Syscall::F_DUPFD_CLOEXEC:
      if (int32_t(arg) < 0) co_return Syscall::EINVAL;
      co_return t->process->fd_table.dup_min(fd, uint32_t(arg), cmd == Syscall::F_DUPFD_CLOEXEC);
    case Syscall::F_GETFD:
      co_return t->process->fd_table.get_cloexec(fd);
    case Syscall::F_SETFD:
      co_return t->process->fd_table.set_cloexec(fd, arg & Syscall::FD_CLOEXEC);
    case Syscall::F_GETFL:
      co_return file->get_fl();
    case Syscall::F_SETFL:
      file->set_status(uint32_t(arg));
      co_return 0;
    case Syscall::F_GETLK:
    case Syscall::F_SETLK:
    case Syscall::F_SETLKW:
    case Syscall::F_OFD_GETLK:
    case Syscall::F_OFD_SETLK:
    case Syscall::F_OFD_SETLKW:
      co_return fcntl_lock(file.operator->(), cmd, arg);
    default:
      co_return Syscall::EINVAL;
    }
  }
  case Syscall::IOCTL: {
    uint64_t fd = c.rdi;
    uint64_t cmd = uint32_t(c.rsi);
    uint64_t arg = c.rdx;

    auto file = t->process->fd_table.get(fd);
    if (file == nullptr) co_return Syscall::EBADF;

    switch (cmd) {
    case Syscall::FIOCLEX:
    case Syscall::FIONCLEX:
      co_return t->process->fd_table.set_cloexec(fd, cmd == Syscall::FIOCLEX);
    case Syscall::FIONBIO:
    case Syscall::FIOASYNC: {
      int on;
      if (!read_user(&on, (void*)arg, sizeof(on))) co_return Syscall::EFAULT;
      uint32_t bit = cmd == Syscall::FIONBIO ? Syscall::O_NONBLOCK : Syscall::O_ASYNC;
      file->set_status(on ? file->status() | bit : file->status() & ~bit);
      co_return 0;
    }
    default:
      co_return co_await file->ioctl(cmd, arg);
    }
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

    auto [readFile, writeFile] = impl::PipeFile::create(flags & Syscall::O_NONBLOCK);

    uint32_t fds[2];
    int64_t result = t->process->fd_table.open_pair(readFile, writeFile, flags & Syscall::O_CLOEXEC, fds);
    if (result) co_return result;
    if (!write_user(pipefd, fds, sizeof(fds))) {
      co_await t->process->fd_table.close(fds[0]); co_await t->process->fd_table.close(fds[1]);
      co_return Syscall::EFAULT;
    }
    co_return 0;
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

    co_return co_await file->seek(offset, whence);
  }
  case Syscall::GETPID: { co_return t->process->pid; }
  case Syscall::GETCWD:
    co_return co_await getcwd(t, (char*)c.rdi, c.rsi);
  case Syscall::CHDIR: {
    auto *path = (char*)c.rdi;

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes)) co_return error;
    path = pathname->bytes;

    UniqueRef<vfs::Lookup> found{new vfs::Lookup};
    vfs::Lookup &lookup = *found.operator->();
    if (int64_t error = co_await vfs::resolve(t->process.operator->(), Syscall::AT_FDCWD, path, vfs::FOLLOW, lookup))
      co_return error;

    if (!co_await vfs::is_dir(lookup.found)) co_return Syscall::ENOTDIR;

    t->process->set_cwd(lookup.found);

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

    if (flags & ~(Syscall::AT_SYMLINK_NOFOLLOW | Syscall::AT_EMPTY_PATH)) co_return Syscall::EINVAL;

    UniqueRef<Path> pathname{new Path};
    if (auto error = copy_path(path, pathname->bytes, flags & Syscall::AT_EMPTY_PATH)) co_return error;
    path = pathname->bytes;

    UniqueRef<vfs::Lookup> found{new vfs::Lookup};
    vfs::Lookup &lookup = *found.operator->();
    uint32_t how = (flags & Syscall::AT_SYMLINK_NOFOLLOW ? 0 : vfs::FOLLOW) |
                   (flags & Syscall::AT_EMPTY_PATH ? vfs::EMPTY_PATH : 0);
    if (int64_t error = co_await vfs::resolve(t->process.operator->(), dir_fd, path, how, lookup)) co_return error;
    if (lookup.found.empty()) co_return Syscall::EACCES;
    if (co_await vfs::is_symlink(lookup.found)) co_return Syscall::ELOOP;
    if (!co_await vfs::is_file(lookup.found)) co_return Syscall::EACCES;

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

    co_return co_await t->process->exec(t, lookup.found.node, path, kargv, kenvp);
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
    KPRINT("ENOSYS: syscall ? (pid ? tid ?) rip ? args ? ? ? ? ? ?\n",
           Dec(c.rax), Dec(t->process->pid), Dec(t->tid), c.rip,
           c.rdi, c.rsi, c.rdx, c.r10, c.r8, c.r9);
    co_return Syscall::ENOSYS;
  }
}

#ifdef SYSCALL_TRACE
constexpr bool TRACE_SYSCALLS = true;
#else
constexpr bool TRACE_SYSCALLS = false;
#endif

void trace_enter(TCB *t) {
  const UserContext &c = t->context;
  KPRINT("strace ?/? syscall ?(? ? ? ? ? ?)\n", Dec(t->process->pid),
         Dec(t->tid), Dec(c.rax), c.rdi, c.rsi, c.rdx, c.r10, c.r8, c.r9);
}

void trace_exit(TCB *t, uint64_t nr, uint64_t result, bool blocked) {
  KPRINT("strace ?/? syscall ? ?= ?\n", Dec(t->process->pid), Dec(t->tid),
         Dec(nr), blocked ? "(blocked) " : "", Dec(int64_t(result)));
}

async<void> finish_syscall(StrongRef<TCB> t, sync<uint64_t> call, uint64_t nr) {
  t->context.rax = co_await call;
  if constexpr (TRACE_SYSCALLS) trace_exit(t.operator->(), nr, t->context.rax, true);
  if (!t->zombie) impl::thread_queue.add(t);
}

} // namespace

bool Syscall::user_range(uintptr_t start, uint64_t len) { return ::user_range(start, len); }
bool Syscall::copy_from_user(void *dst, const void *usrc, uint64_t len) { return read_user(dst, usrc, len); }
bool Syscall::copy_to_user(void *udst, const void *src, uint64_t len) { return write_user(udst, src, len); }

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
    const uint64_t nr = raw->context.rax;
    if constexpr (TRACE_SYSCALLS) trace_enter(raw);
    sync<uint64_t> call = dispatch(raw);

    if (call.await_ready()) {
      raw->context.rax = uint64_t(call.await_resume());
      if constexpr (TRACE_SYSCALLS) trace_exit(raw, nr, raw->context.rax, false);
      resume_user = !raw->zombie;
      if (!resume_user) {
        ccb->current_thread = nullptr;
        drop_to_kernel_cr3();
      }
    } else {
      ccb->current_thread = nullptr;
      if (raw->zombie) drop_to_kernel_cr3();
      finish_syscall(hold, std::move(call), nr);
    }
  }

  if (resume_user) raw->resume();
  bounce_to_yield_();
}
