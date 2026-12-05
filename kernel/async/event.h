#pragma once

#include "lib/handle_queue.h"
#include "spin_lock.h"

// Check, wait, and trigger under one lock.
// Wait releases and reacquires that lock.
class Event {
  HandleQueue<NoLock> waiting;

public:
  struct Wait {
    Event &event;
    SpinLock &lock;

    bool await_ready() { return false; }
    void await_suspend(std::coroutine_handle<> handle) {
      event.waiting.add(handle);
      lock.unlock();
    }
    void await_resume() { lock.lock(); }
  };

  Wait wait(SpinLock &lock) { return {*this, lock}; }

  // The predicate's lock must be held.
  void trigger() {
    HandleQueue<NoLock> handles = waiting.remove_all();
    impl::ready_queue.add(handles);
  }
};
