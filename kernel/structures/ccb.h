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

#pragma once

#include "gdt.h"
#include "memory/physmem.h"
#include "tlb.h"
#include <cstdint>
namespace impl
{
struct TCB;

// GS points to this core's CCB
struct CCB {
  CCB *self;        // has to be first, current() reads GS:0
  uint32_t id;      // 0 .. Sys::core_count - 1
  uint32_t apic_id; // the local APIC's ID

  // used by the syscallHandler_ (assembly). Be careful.

  // Kernel entry restarts at stack top
  uint64_t stack_top;
  // The thread this core is running in user mode, nullptr if none
  TCB *current_thread = nullptr;
  // scratch for the system call entry, the user's RSP
  uint64_t user_rsp = 0;

  // FS base for kernel code on this core (its thread_local variables)
  uint64_t kernel_fs;
  // Loaded on every kernel entry
  uint64_t kernel_cr3;

  TLB::Mailbox tlb_mailbox; // shootdown requests for this core

  GDT gdt; // this core's GDT and TSS

  PhysMem::CoreCache frame_cache;

  CCB(uint32_t id, uint32_t apic_id, uint64_t stack_top);
  CCB() = delete;
  CCB(const CCB &) = delete;
  CCB &operator=(const CCB &) = delete;

  // Never cache across suspension
  static CCB *current() {
    CCB *ccb;
    asm volatile("mov %%gs:0, %0" : "=r"(ccb));
    return ccb;
  }

  // After TLS, before other CCB access
  static void init_core(uint32_t id, uint32_t apic_id, uint64_t stack_top);

};
} // namespace impl
