/* Copyright (C) 2025-2026 Ahmed Gheith and contributors.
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

#include <coroutine>

#include "lib/print.h"
#include "spin_lock.h"

// Runs inline until suspension
template <typename T> struct [[nodiscard]] sync {

  struct promise_type {
    SpinLock spin;
    bool done{false}; // Caller dropped or coroutine finished

    std::coroutine_handle<> wakeup{
        nullptr};

    T value{}; // Valid after completion

    sync<T> get_return_object() { return sync<T>{this}; }

    std::suspend_never initial_suspend() const noexcept { return {}; }

    struct FinalAwaiter {
      promise_type *promise;

      explicit FinalAwaiter(promise_type *p) : promise(p) {}

      bool await_ready() const noexcept {
        promise->spin.lock();
        // Dropped caller permits immediate destruction
        if (promise->done) {
          promise->spin.unlock();
          return true;
        }

        // Publish completion only after suspension
        return false;
      }
      std::coroutine_handle<>
      await_suspend(std::coroutine_handle<promise_type> h) const noexcept {
        // Lock carried from await_ready
        ASSERT(!promise->done);

        promise->done = true;

        auto w = promise->wakeup;
        if (w) {
          promise->wakeup = nullptr;
          promise->spin.unlock();
          return w;
        } else {
          promise->spin.unlock();
          return std::noop_coroutine();
        }
      }
      void await_resume() const noexcept {}
    };

    FinalAwaiter final_suspend() noexcept { return FinalAwaiter{this}; }

    void unhandled_exception() const noexcept {
      KPANIC("?", "Unhandled exception in sync<T>");
    }

    void return_value(const T &v) noexcept { value = v; }
  };

  promise_type *promise;
  sync(promise_type *p) : promise(p) { ASSERT(p != nullptr); }

  ~sync() {
    if (promise == nullptr)
      return;

    promise->spin.lock();
    if (promise->done == 0) {
      // Coroutine will destroy its frame
      promise->done = 1;
      promise->spin.unlock();
    } else {
      ASSERT(promise->done == 1);
      ASSERT(promise->wakeup == nullptr);
      promise->done = 2;
      promise->spin.unlock();
      std::coroutine_handle<promise_type>::from_promise(*promise).destroy();
    }
  }

  sync(const sync &) = delete;
  sync &operator=(const sync &) = delete;

  sync(sync &&other) noexcept : promise(other.promise) {
    other.promise = nullptr;
  }

  bool await_ready() noexcept {
    ASSERT(promise);
    LockGuard g{promise->spin};
    return promise->done == 1;
  }

  bool await_suspend(std::coroutine_handle<> h) const noexcept {
    ASSERT(promise);
    LockGuard g{promise->spin};
    if (promise->done == 0) {
      ASSERT(promise->wakeup == nullptr);
      promise->wakeup = h;
      return true;
    } else {
      return false;
    }
  }

  T await_resume() const noexcept {
    ASSERT(promise);
    return promise->value;
  }
};


template <> struct [[nodiscard]] sync<void> {

  struct promise_type {
    SpinLock spin;
    bool done{false}; // Caller dropped or coroutine finished

    std::coroutine_handle<> wakeup{
        nullptr};

    sync<void> get_return_object() { return sync<void>{this}; }

    std::suspend_never initial_suspend() const noexcept { return {}; }

    struct FinalAwaiter {
      promise_type *promise;

      explicit FinalAwaiter(promise_type *p) : promise(p) {}

      bool await_ready() const noexcept {
        promise->spin.lock();
        // Dropped caller permits immediate destruction
        if (promise->done) {
          promise->spin.unlock();
          return true;
        }

        // Publish completion only after suspension
        return false;
      }
      std::coroutine_handle<>
      await_suspend(std::coroutine_handle<promise_type> h) const noexcept {
        // Lock carried from await_ready
        ASSERT(!promise->done);

        promise->done = true;

        auto w = promise->wakeup;
        if (w) {
          promise->wakeup = nullptr;
          promise->spin.unlock();
          return w;
        } else {
          promise->spin.unlock();
          return std::noop_coroutine();
        }
      }
      void await_resume() const noexcept {}
    };

    FinalAwaiter final_suspend() noexcept { return FinalAwaiter{this}; }

    void unhandled_exception() const noexcept {
      KPANIC("?", "Unhandled exception in sync<T>");
    }

    void return_void() noexcept {}
  };

  promise_type *promise;
  sync(promise_type *p) : promise(p) { ASSERT(p != nullptr); }

  ~sync() {
    if (promise == nullptr)
      return;

    promise->spin.lock();
    if (promise->done == 0) {
      // Coroutine will destroy its frame
      promise->done = 1;
      promise->spin.unlock();
    } else {
      ASSERT(promise->done == 1);
      ASSERT(promise->wakeup == nullptr);
      promise->done = 2;
      promise->spin.unlock();
      std::coroutine_handle<promise_type>::from_promise(*promise).destroy();
    }
  }

  sync(const sync &) = delete;
  sync &operator=(const sync &) = delete;

  sync(sync &&other) noexcept : promise(other.promise) {
    other.promise = nullptr;
  }

  bool await_ready() noexcept {
    ASSERT(promise);
    LockGuard g{promise->spin};
    return promise->done == 1;
  }

  bool await_suspend(std::coroutine_handle<> h) const noexcept {
    ASSERT(promise);
    LockGuard g{promise->spin};
    if (promise->done == 0) {
      ASSERT(promise->wakeup == nullptr);
      promise->wakeup = h;
      return true;
    } else {
      return false;
    }
  }

  void await_resume() const noexcept {}
};
