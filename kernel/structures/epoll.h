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
    StrongRef<OpenFile> file;
    uint32_t event;
    uint64_t contents;
    WatchedFd* next;

    WatchedFd(EPollFile* epoll, int fileDescriptor, StrongRef<OpenFile> file, EPoll request, WatchedFd* next):
      epoll(epoll), fileDescriptor(fileDescriptor), file(file), event(request.event),
        contents(request.contents), next(next) {}


    void wake(uint32_t) override { epoll->waiter.wakeup(); }
  };
  WatchedFd* head = nullptr;

  WatchedFd* getWatched(int fd) {
    for (WatchedFd* wf = head; wf != nullptr; wf = wf->next) {
      if (wf->fileDescriptor == fd) return wf;
    }
    return nullptr;
  }


public:
  WaitingThread waiter;
  EPollFile() : OpenFile(EPOLL, true, true) {}
  ~EPollFile() override {
      while (head) {
        WatchedFd *w = head;
        head = head->next;
        w->file->poll_queue.remove(w);
        delete w;
      }
  }

  // get epollfile if applicable else null
  static EPollFile* from(StrongRef<OpenFile> &file) {
    if (file == nullptr || file->type != EPOLL) return nullptr;
    else return (EPollFile *)file.operator->();
  }

  /** adding the file we need to watch to the watched files */
  void add(int fd, StrongRef<OpenFile> file, EPoll poll_request) {
    LockGuard g{spin};
    head = new WatchedFd(this, fd, file, poll_request, head);
    file->poll_queue.add(head);
    waiter.wakeup();
  }

  /** marking what we need to watch for within said file (requested watch or wtv) */
  void modify(int fd, EPoll request) {
    LockGuard g{spin};
    WatchedFd* wf = getWatched(fd);
    if (wf == nullptr) return;
    else {
      wf->event = request.event;
      wf->contents = request.contents;
      waiter.wakeup();
    }
  }

  /** no longer watching this file */
  void remove(int fd) {
    LockGuard g{spin};
    WatchedFd* prev = nullptr, *current = head;
    while (current != nullptr && current->fileDescriptor != fd) {
      prev = current; current = current->next;
    }
    if (current == nullptr) return;
    else if (prev == nullptr) head = current->next;
    else prev->next = current->next;
    current->file->poll_queue.remove(current);
    delete current;
  }

  /** return number of fd poll masks who are ready */
  int64_t poll_whos_ready(EPoll* to, int64_t byffer_capacity) {
    LockGuard g{spin};
    int64_t res = 0;
    for (WatchedFd* wf = head; wf != nullptr && res < byffer_capacity; wf = wf->next) {
      uint32_t readyBits = (wf->file->poll_mask() & (wf->event | Poll::ERR | Poll::HUP));
      if (readyBits != 0) to[res++] = {readyBits, wf->contents};
    }
    return res;
  }
};
}
