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

#include "async/atomic.h"
#include "memory/vmm.h"
#include <coroutine>
#include <cstdint>


namespace TLB {

class Shootdown;

// A pending request in a core's mailbox
struct Node {
  Shootdown *request;
  Node *next;
};

// Owner drains entire stack to avoid ABA
struct Mailbox {
  Node *head = nullptr;

  void push(Node *node) {
    Node *old = __atomic_load_n(&head, __ATOMIC_RELAXED);
    do {
      node->next = old;
    } while (!__atomic_compare_exchange_n(&head, &old, node, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  }

  Node *take_all() {
    if (__atomic_load_n(&head, __ATOMIC_RELAXED) == nullptr) {
      return nullptr;
    }
    return __atomic_exchange_n(&head, nullptr, __ATOMIC_ACQUIRE);
  }
};

// The vector of the shootdown IPI
constexpr uint8_t VECTOR = 51;

// Called once, after IDT::init_system
extern void init_system();

// After TLS, CCB, IDT initialization
extern void init_core();

// Drain this core's shootdown mailbox (safe to call with IF=0)
extern void poll();

// Clear PTEs first, retain frames until completion
class Shootdown {
  const VPN start_;
  const VPN end_;
  // Unflushed cores plus initiator until suspension
  Atomic<uint64_t> pending_;
  HandleQueue<NoLock> waiter_; // should only ever be populated with one handle

public:
  Shootdown(VPN start, VPN end) : start_(start), end_(end), pending_(0) {}
  Shootdown(const Shootdown &) = delete;
  Shootdown &operator=(const Shootdown &) = delete;

  bool await_ready();
  bool await_suspend(std::coroutine_handle<void> h);
  void await_resume() {}

  // May destroy this by resuming waiter
  void ack();
};

} // namespace TLB
