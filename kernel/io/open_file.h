#pragma once

#include <cstdint>

#include "async/atomic.h"
#include "async/poll_queue.h"
#include "async/spin_lock.h"
#include "async/sync.h"
#include "lib/shared.h"
#include "syscall.h"

class Node;

namespace vfs {
class PseudoNode;
}

namespace impl {

bool current_thread_dead();

enum FileType { SEEKING, CONSOLE, PIPE, INPUT, SOCKET, EPOLL, EVENTFD, TIMERFD, AUDIO, OTHER };

struct FileStat {
  uint64_t dev = 0;
  uint64_t ino = 0;
  uint64_t nlink = 1;
  uint32_t mode = 0;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint64_t rdev = 0;
  int64_t size = 0;
  uint64_t blksize = 4096;
  uint64_t blocks = 0;
  int64_t atime = 0, mtime = 0, ctime = 0;
};

class OpenFile {
protected:
  OpenFile(FileType type, bool rd, bool wr, uint32_t status = 0)
      : rd(rd), wr(wr), type(type), status_flags(status & Syscall::O_STATUS_FLAGS) {}
  OpenFile(bool rd, bool wr, uint32_t status = 0) : OpenFile(OTHER, rd, wr, status) {}

public:
  WeakRef<OpenFile> self;
  const bool rd;
  const bool wr;
  const FileType type;

  PollQueue poll_queue;
  Atomic<uint64_t> fd_refs{0};

  virtual ~OpenFile() = default;

  OpenFile(const OpenFile &) = delete;
  OpenFile &operator=(const OpenFile &) = delete;

  uint32_t status() const { return __atomic_load_n(&status_flags, __ATOMIC_ACQUIRE); }
  bool nonblocking() const { return status() & Syscall::O_NONBLOCK; }
  bool is_nonblocking() const { return nonblocking(); }
  void set_nonblocking(bool on) {
    if (on) __atomic_fetch_or(&status_flags, uint32_t(Syscall::O_NONBLOCK), __ATOMIC_ACQ_REL);
    else __atomic_fetch_and(&status_flags, ~uint32_t(Syscall::O_NONBLOCK), __ATOMIC_ACQ_REL);
  }
  void set_status(uint32_t flags) {
    __atomic_store_n(&status_flags, flags & Syscall::O_STATUS_FLAGS, __ATOMIC_RELEASE);
  }
  virtual uint32_t get_fl() const {
    uint32_t mode = rd && wr ? Syscall::O_RDWR : wr ? Syscall::O_WRONLY : Syscall::O_RDONLY;
    return mode | status();
  }

  virtual sync<int64_t> read(char *buf, uint64_t len);
  virtual sync<int64_t> write(const char *buf, uint64_t len);

  virtual sync<int64_t> read_user(char *ubuf, uint64_t len);
  virtual sync<int64_t> write_user(const char *ubuf, uint64_t len);

  virtual bool fill_reads() const { return false; }

  virtual sync<int64_t> seek(int64_t offset, uint64_t whence);
  virtual sync<int64_t> pread(char *buf, uint64_t len, uint64_t offset);
  virtual sync<int64_t> pwrite(const char *buf, uint64_t len, uint64_t offset);
  virtual sync<int64_t> getdents(char *buf, uint64_t len);

  virtual sync<int64_t> ioctl(uint64_t cmd, uint64_t arg);

  virtual sync<int64_t> mmap(void *addr, uint64_t length, int prot, int flags, uint64_t offset);

  virtual sync<int64_t> stat(FileStat &out);
  virtual uint32_t mode() const { return 0; }

  virtual sync<int64_t> fsync();
  virtual sync<int64_t> truncate(uint64_t length);

  virtual StrongRef<Node> node();
  virtual StrongRef<vfs::PseudoNode> pseudo();

  virtual uint32_t poll_mask() { return Poll::IN | Poll::RDNORM | Poll::OUT | Poll::WRNORM; }
  virtual sync<void> close_cleanup() { co_return; }

private:
  uint32_t status_flags;
};

}
