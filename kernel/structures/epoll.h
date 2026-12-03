#pragma once

#include "async/atomic.h"
#include "async/poll_queue.h"
#include "async/spin_lock.h"
#include "lib/shared.h"
#include "structures/pcb.h"
#include "structures/polling.h"

namespace impl {
struct [[gnu::packed]] EPoll {
  uint32_t event;
  uint64_t contents;
};

class EPollFile: public OpenFile {
  SpinLock spin;
  struct WatchedFd: PollWaiter {
    EPollFile* epoll;
    int fileDescriptor;
    // Keep the PollQueue alive until we unsubscribe. A weak reference alone
    // races destruction between failed promotion and file_closed(). fd_refs
    // (not this pin) determines last-descriptor cleanup/removal.
    StrongRef<OpenFile> file;
    uint32_t event;
    uint64_t contents;
    WatchedFd* next;
    uint32_t last_mask = 0, pending = 0;
    bool armed = true;

    WatchedFd(EPollFile* epoll, int fileDescriptor, StrongRef<OpenFile> file, EPoll request, WatchedFd* next):
      epoll(epoll), fileDescriptor(fileDescriptor), file(file), event(request.event),
        contents(request.contents), next(next) {}


    void wake(uint32_t mask) override {
      uint32_t previous = __atomic_exchange_n(&last_mask, mask, __ATOMIC_ACQ_REL);
      __atomic_fetch_or(&pending, mask & ~previous, __ATOMIC_RELEASE);
      epoll->poll_queue.notify(Poll::IN | Poll::RDNORM);
    }
    void file_closed() override { epoll->poll_queue.notify(Poll::IN | Poll::RDNORM); }
  };
  WatchedFd* head = nullptr;

  WatchedFd* getWatched(int fd, const StrongRef<OpenFile> &file) {
    for (WatchedFd* wf = head; wf != nullptr; wf = wf->next) {
      if (wf->fileDescriptor == fd && StrongRef<OpenFile>{wf->file} == file) return wf;
    }
    return nullptr;
  }

  void prune_closed() {
    auto **at = &head;
    while (*at) {
      auto *wf = *at;
      if (wf->file->fd_refs.get()) { at = &wf->next; continue; }
      *at = wf->next;
      wf->file->poll_queue.remove(wf);
      delete wf;
    }
  }


public:
  static constexpr uint32_t EDGE = 1u << 31, ONESHOT = 1u << 30;
  static constexpr uint32_t EVENTS = Poll::IN | Poll::PRI | Poll::OUT | Poll::ERR | Poll::HUP |
      Poll::RDNORM | Poll::RDBAND | Poll::WRNORM | Poll::WRBAND | Poll::RDHUP | EDGE | ONESHOT;
  EPollFile() : OpenFile(EPOLL, true, true) {}
  ~EPollFile() override {
      while (head) {
        WatchedFd *w = head;
        head = head->next;
        StrongRef<OpenFile> file{w->file};
        if (file != nullptr) file->poll_queue.remove(w);
        delete w;
      }
  }

  // get epollfile if applicable else null
  static EPollFile* from(StrongRef<OpenFile> &file) {
    if (file == nullptr || file->type != EPOLL) return nullptr;
    else return (EPollFile *)file.operator->();
  }

  uint32_t poll_mask() override {
    LockGuard g{spin};
    for (auto *wf = head; wf; wf = wf->next) {
      StrongRef<OpenFile> file{wf->file};
      if (!wf->armed || file == nullptr || !file->fd_refs.get()) continue;
      uint32_t ready = file->poll_mask() & (wf->event | Poll::ERR | Poll::HUP);
      if (wf->event & EDGE) ready &= __atomic_load_n(&wf->pending, __ATOMIC_ACQUIRE);
      if (ready) return Poll::IN | Poll::RDNORM;
    }
    return 0;
  }

  /** adding the file we need to watch to the watched files */
  int64_t add(int fd, StrongRef<OpenFile> file, EPoll poll_request) {
    LockGuard g{spin};
    prune_closed();
    if (getWatched(fd, file)) return Syscall::EEXIST;
    // Nested epoll is explicitly unsupported; disallow cycles, including self.
    if (file->type == EPOLL || file->type == SEEKING) return Syscall::EPERM;
    if (poll_request.event & ~EVENTS) return Syscall::EINVAL;
    head = new WatchedFd(this, fd, file, poll_request, head);
    file->poll_queue.add(head);
    head->wake(file->poll_mask());
    return 0;
  }

  /** marking what we need to watch for within said file (requested watch or wtv) */
  int64_t modify(int fd, StrongRef<OpenFile> file, EPoll request) {
    LockGuard g{spin};
    if (request.event & ~EVENTS) return Syscall::EINVAL;
    WatchedFd* wf = getWatched(fd, file);
    if (wf == nullptr) return Syscall::ENOENT;
    else {
      wf->event = request.event;
      wf->contents = request.contents;
      wf->armed = true;
      __atomic_store_n(&wf->last_mask, 0, __ATOMIC_RELEASE);
      wf->wake(file->poll_mask());
    }
    return 0;
  }

  /** no longer watching this file */
  int64_t remove(int fd, StrongRef<OpenFile> file) {
    LockGuard g{spin};
    WatchedFd* prev = nullptr, *current = head;
    while (current != nullptr && !(current->fileDescriptor == fd && StrongRef<OpenFile>{current->file} == file)) {
      prev = current; current = current->next;
    }
    if (current == nullptr) return Syscall::ENOENT;
    else if (prev == nullptr) head = current->next;
    else prev->next = current->next;
    file->poll_queue.remove(current);
    delete current;
    return 0;
  }

  /** return number of fd poll masks who are ready */
  int64_t poll_whos_ready(EPoll* to, int64_t byffer_capacity) {
    LockGuard g{spin};
    int64_t res = 0;
    WatchedFd **at = &head;
    while (*at && res < byffer_capacity) {
      WatchedFd *wf = *at;
      StrongRef<OpenFile> file{wf->file};
      if (file == nullptr || file->fd_refs.get() == 0) {
        *at = wf->next;
        if (file != nullptr) file->poll_queue.remove(wf);
        delete wf;
        continue;
      }
      at = &wf->next;
      if (!wf->armed) continue;
      uint32_t pending = __atomic_exchange_n(&wf->pending, 0, __ATOMIC_ACQ_REL);
      uint32_t readyBits = file->poll_mask() & (wf->event | Poll::ERR | Poll::HUP);
      if (wf->event & EDGE) readyBits &= pending;
      if (readyBits != 0) {
        to[res++] = {readyBits, wf->contents};
        if (wf->event & ONESHOT) wf->armed = false;
      }
    }
    // Round robin when maxevents truncates the scan; a busy head must not
    // indefinitely starve another ready descriptor further down the list.
    if (*at && res == byffer_capacity) {
      auto *rest = *at;
      *at = nullptr;
      auto *tail = rest;
      while (tail->next) tail = tail->next;
      tail->next = head;
      head = rest;
    }
    return res;
  }
};
}
