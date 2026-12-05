# PlaybackState and AudioFile kernel tests

Run from the repository root:

```sh
make -f tests/audio/Makefile -j4 run QEMU_TIMEOUT=45
```

The command builds the test image and boots it once with one core and once with
four cores. Each boot has a 45-second timeout. A failed check or boot failure
makes the runner return 1 and `make` return a nonzero status.

To rerun an existing image without a build:

```sh
python3 tests/audio/run.py --smp 1 4 --timeout 45
```

## Requirements and isolation

- GCC 14, matching the kernel's compiler requirement. The Makefile uses
  `/u/gheith/public/tools26/bin` when available; otherwise it uses `gcc-14` and
  `g++-14`. Override `TOOLS_DIR` if needed.
- QEMU with the kernel's required CPU features, including x2APIC. The runner
  prefers `/u/gheith/public/tools26/bin/qemu-system-x86_64`, then QEMU on `PATH`.
  Use `--qemu /path/to/qemu-system-x86_64` to select another executable.
- A host C compiler, Python 3, `sgdisk`, and mtools (`mformat`, `mmd`, `mcopy`).

All compiled objects, the Limine installer, kernel ELF, boot image, and logs go
under `build/playback-state-tests/`. This Makefile does not invoke the root
Makefile, replace the normal boot image, or write into `kernel/` or `limine/`.

The test kernel excludes `kernel/kernel_main.cc` and supplies its own
`async<void> kernel_main()` and `impl::fs` definition. It does not mount a
filesystem, launch `/sbin/init`, attach a ramdisk, or use audio hardware.
`PlaybackState`, SpinLock, Event, coroutines, the scheduler, page tables, and
`VMM::copy_user_` are the real kernel implementations, not host substitutes or
mocks. User-copy tests call the public seam
`audio_write_from_user(PlaybackState&, generation, user_source, byte_count)`.
Separate file tests construct `impl::AudioFile` from `structures/pcb.h` and call
its virtual `read()` and `write()` through `StrongRef<impl::OpenFile>`.

## PCM units and storage

`write_frames(generation, source, frame_count)` takes a count of PCM frames and
returns accepted **bytes**, or a negative syscall error. One `PCMFrame` contains
two signed 16-bit stereo samples and occupies four bytes. A nonzero call copies
`min(frame_count, 1024)` frames into one slot. An oversized request therefore
returns a partial result of 4,096 bytes; the caller can advance the source by the
accepted frame count and retry the remainder. `write_period()` is the compatible
1,024-frame wrapper.

A zero-frame call returns zero before pointer, phase, generation, or capacity
checks. It accepts `nullptr` and does not allocate or queue audio. A nonzero null
source returns `EINVAL`, including on full, stopped, failed, and stale-generation
streams. With a valid nonzero source, stopped or stale-generation calls return
`EPIPE`; a current-generation failed stream returns `ENODEV`.

Each occupied slot reserves **1,024 storage frames**, even when it contains only
one valid frame. `snapshot().reserved_frames` counts allocated storage, not the
sum of valid audio frames. `try_take_ready()` reports the valid count in
`ConsumerBuffer.frame_count` and retains the whole storage reservation. Consumers
must read only that valid prefix, not the unused tail. `complete_period()` releases
the whole slot and clears its valid count. Successful `rearm_after_quiesce()`
discards ready audio and resets storage and valid counts.

The frame-based helpers require a trusted, aligned kernel source in normal
coroutine context. The source remains readable and unchanged until the write
returns, including while it blocks. `write_bytes()` also accepts unaligned kernel
byte buffers. It rejects lengths that do not contain complete frames and stages
accepted bytes in aligned PCM storage.

A consumer borrows the copied data until its ticket completes. The frame and
byte-adapter cases use kernel sources; separate user-copy cases use mapped user
virtual addresses. No case mixes raw reservations with buffered slots.

## Checks

Twenty-two cases use the public `PlaybackState` interface. Seven more exercise
`audio_write_from_user()`, and eight exercise `AudioFile` through the public
`OpenFile` interface plus file control methods. All observe audio through public
snapshot, consumer, and control operations. Reservation cases never call buffered
operations. Buffered, user-copy, and file cases never call `reserve()` or
`release()`.

### Reservation cases

1. Fresh state is accepting and empty, grants all 4,096 frames, and returns to
   empty after release.
2. Zero, partial, and oversized requests; bounded capacity; invalid over-release.
3. A full state actually suspends a reservation. Invalid and zero releases leave
   it blocked; a real release wakes it and grants only the available frames.
4. Stop wakes two blocked reservations with `EPIPE`, rejects later nonzero
   reservations, preserves outstanding capacity, and is idempotent.
5. Failure wakes two blocked reservations with `ENODEV`. Stale failure is rejected;
   stop does not erase failure, and a failed stream cannot rearm.
6. Rearm rejects an active stream, advances the stopped stream's generation,
   clears old reservations, and rejects stale reserve/release/fail operations
   without changing new reservations.
7. A blocked old-generation reservation returns `EPIPE` across stop/rearm and
   cannot consume new-generation capacity. Stale reservations also reject when
   the new generation is full.

### Buffered cases

1. `write_period()` copies all 1,024 stereo frames and returns 4,096 bytes.
   The test overwrites the source, then compares every copied frame. A null
   source returns `EINVAL` without reserving capacity.
2. A one-frame write returns four bytes and copies its source. The consumer gets
   exactly one valid frame, and its whole storage slot stays reserved until
   completion. Duplicate completion is rejected.
3. Zero-frame writes with valid and null sources complete immediately and return
   zero on empty, full, stopped, failed, and stale-generation streams. They leave
   storage, phase, and generation unchanged. Nonzero null writes complete with
   `EINVAL` in each state. Direct short writes check `EPIPE` after stop or with a
   stale generation, and `ENODEV` after failure. Rearm discards old short periods
   and publishes the new short period's valid count.
4. Four consumer-owned 17-frame periods suspend a one-frame `write_frames()`
   call. Zero/null requests do not finish the blocked writer or queue extra audio.
   One completion wakes the writer with exactly four accepted bytes. Its source
   is then overwritten and the copied frame checked; the other leases stay valid.
5. Mixed writes of 1, 17, 200, and 1,024 frames preserve FIFO order and all valid
   PCM data after source overwrite. Each write reserves a whole slot, each take
   retains it, and out-of-order completions each release a whole slot.
6. A full period is completed while the other three slots remain consumer-owned,
   forcing its slot to be reused for 17 frames. The new valid count and prefix are
   checked without reading the stale tail. The old ticket cannot release the new
   short lease, and the other full leases remain intact.
7. An actual 2,048-frame source produces a partial 4,096-byte result using one
   slot. Retrying the remaining source frames uses a second slot. After source
   overwrite, the two consumer buffers contain all 2,048 original frames in order
   with no extra ready entry.
8. Completion rejects duplicate tickets, wrong generations, out-of-range slots,
   and wrong sequences without releasing capacity.
9. The ready queue keeps FIFO order across wrap, despite out-of-order consumer
   completions. Each completion releases exactly one period.
10. A stale same-generation ticket cannot release a reused slot, either before or
    after the consumer takes it. All other slots remain consumer-owned to force
    reuse of the released slot. The replacement ticket has a different sequence.
11. Taking a period does not release capacity. Four consumer-owned full periods
    suspend a real `write_period()` call. One completion wakes the writer without
    changing the other consumer leases.
12. Stop cancels a suspended buffered writer with `EPIPE`. Rearm rejects a held
    consumer lease and preserves its PCM data. Completion releases the lease and
    permits rearm.
13. Rearm discards ready audio, clears capacity, and advances the generation. A
    suspended old writer returns `EPIPE` without consuming new capacity. Old
    generations cannot write or complete a new consumer lease.
14. Failure cancels a suspended buffered writer with `ENODEV`. The old consumer
    can still read and complete its lease. Stop preserves failure, and rearm
    remains invalid after completion.

### Byte-adapter case

The byte-adapter case rejects a seven-byte request without allocating storage.
A zero-byte request accepts a null source. An eight-byte request starts one byte
past an aligned array, so the input is deliberately unaligned for `PCMFrame`.
The test overwrites the source after submission. The consumer still receives two
frames with the original left/right values. Completion releases the storage.

### User-copy cases

1. An eight-byte source begins one byte into a mapped user page. The helper
   accepts both stereo frames. Overwriting user memory after the call does not
   change the consumer's PCM data, valid count, or generation ticket.
2. An unmapped guard page faults after five, three, or zero readable bytes of an
   eight-byte request. Five copied bytes produce exactly four accepted bytes and
   one valid stereo frame; three or zero produce `EFAULT` and no queued audio.
   The consumer never reads a trailing partial frame or an unused slot tail.
3. Seven-byte requests return `EINVAL` without reserving or queuing audio,
   including with an unmapped or null source. Zero bytes return zero for null and
   invalid addresses. Nonzero null, below-range, kernel, high canonical,
   noncanonical, range-end, crossing-range-end, and overflowing address/length
   requests return `EFAULT`. The page below `VA_END` is resident, so crossing the
   boundary must reject even though its first complete frame is readable. A
   four-byte request ending exactly at `VA_END` succeeds.
4. A resident 8,192-byte user source returns a partial 4,096-byte result. Advancing
   the pointer by that result and retrying accepts the remaining 4,096 bytes.
   Both consumer periods preserve every original PCM frame after source overwrite.
5. Four one-frame user writes occupy all storage slots. Four consumer leases keep
   a fifth user write blocked. Overwriting its source while it waits cannot alter
   its staged PCM; one completion wakes it with four accepted bytes. Other leases
   remain intact. Zero-byte calls with null, valid, and invalid pointers return
   immediately while storage is full.
6. A copied user writer waits behind four ready slots. Stop cancels it with
   `EPIPE`, including across a stop/rearm generation change. A stale generation
   cannot consume the new generation's capacity or publish old PCM. Zero bytes
   still succeed on stopped and stale-generation streams.
7. Failure cancels a copied, blocked user writer with `ENODEV`. Later nonzero
   valid writes fail, zero-byte calls still succeed, and old storage stays reserved.

### AudioFile cases

1. Virtual calls expose `AUDIO`, `rd=false`, and `wr=true`; `seeking()` returns
   null. Reads, including zero-length reads, return encoded `EBADF`. Null and
   invalid zero-byte writes return zero immediately without allocating storage.
   Invalid lengths return encoded `EINVAL`; null, unmapped, and kernel sources
   return encoded `EFAULT`. An unaligned mapped-user write copies two stereo
   frames that survive source overwrite.
2. A virtual 8,192-byte user write returns 4,096 bytes and uses one slot. Retrying
   the remainder uses a second slot. Both consumer periods retain all original
   samples in order after user-memory overwrite.
3. Virtual writes cross the real guard-page boundary with five, three, or zero
   readable bytes. Only the five-byte prefix yields one complete four-byte frame;
   the other requests return encoded `EFAULT` without queued audio.
4. Dropping the controller's `StrongRef<PlaybackState>` leaves playback alive
   while the base-typed file owns it. Public weak-reference promotion succeeds
   then, and fails after the final file owner is dropped. This tests ownership,
   not descriptor close or close-triggered cancellation.
5. A full pool blocks an active virtual writer. A second writer with an unmapped
   source also suspends behind it: without serialization, that faulting request
   would immediately return `EFAULT`. Zero-byte file writes still finish while
   the writer lock is held. Snapshot, stop, and rearm controls remain reachable.
   Stop settles the first writer with `EPIPE`, then the second with `EFAULT`.
6. Four consumer leases block two valid virtual writers. Completing one lease
   lets the active writer publish its pre-wait PCM copy. Completing that new
   period lets the queued file writer publish its own PCM. The remaining leases
   stay intact, and every lease is completed.
7. Two valid writers start before stop/rearm: one waits for storage and one for
   the file lock. Both return encoded `EPIPE`, including the lock waiter that
   must retain its pre-lock generation. Neither publishes into the new stream;
   a later new-generation write succeeds with only its own PCM.
8. Playback failure settles active and queued file writers with encoded
   `ENODEV`. Later valid writes also fail, zero bytes still succeed, stop preserves
   failure, and rearm remains rejected.

`SeekingFile::write()` and `AudioFile::write()` share a `char*` signature but not
its buffer contract. Generic `buffered_io` supplies a **kernel bounce buffer** to
regular-file writes; `AudioFile` expects the **original user pointer** and performs
its own user copy. The kernel-source rejection case demonstrates why audio must
bypass that generic bounce-buffer path. These direct virtual-call tests do not
call the actual `WRITE` syscall dispatcher or verify that bypass is wired in.

Each file case creates one base-typed strong owner from the new `AudioFile`
pointer. Its raw typed pointer is borrowed only for stop, snapshot, and rearm
while that owner is alive. No case creates independent base and derived reference
control blocks for the same allocation. Every started write is awaited before
the file owner is released.

#### Mapped-user fixture

One test-only fixture calls `impl::AddressSpace::create()` and `impl::map()` to
map two adjacent low-address pages plus the last page below `VA_END`, all with
`user=true`. The next page after the low pair stays unmapped. Each user-copy case
loads that address space's CR3 with `current_thread == nullptr`, then restores
its entry CR3 and thread context. All successful nonzero helper and virtual file
writes receive real user virtual addresses, never a kernel array disguised as a
user source.

The MMU reads the mapped pages. On a guard-page fault, the real page-fault handler
recognizes the user-copy instruction and returns through `copy_user_fault_`;
`VMM::copy_user_` reports **bytes not copied**. The fixture neither mocks that
result nor fabricates a PCB/TCB. Its resident mappings have no process VMAs, so
this covers resident user memory and no-current-TCB copy-fault recovery, not
process demand paging or syscall entry.

The fixture, its address-space root, page tables, and three mapped data frames
are deliberately retained until guest shutdown. A coroutine may resume on a
peer and leave that CR3 loaded there after its caller restores its own context.
Retaining this one bounded fixture avoids freeing a root still cached by another
core. These tests do not claim address-space teardown or reclamation coverage.
Every started audio operation is awaited before its `PlaybackState` is destroyed.

The suspension checks inspect the public awaitable from `reserve()`,
`write_frames()`, `write_period()`, `audio_write_from_user()`, or virtual
`OpenFile::write()`: `!pending.await_ready()` before release, completion, stop, or
failure. Zero-count checks require immediate readiness, as do helper-only
invalid/null requests. A serialized nonzero file write may wait for the writer
lock even when its pointer is invalid. No check uses sleeps. PCM matchers validate
the pointer and exact frame count before reading, and never inspect beyond the
valid prefix. Each case awaits every started operation before destroying its
state or file owner, including error paths and operations already queued to
resume. With one core, the rearm cases advance the generation before the old
writer can resume. With four cores, either order must reject the old writer.

Reservation cases after the fresh-state case use public `stop()` and
`rearm_after_quiesce()` to establish an independent empty stream. Buffered cases
use constructor state directly. These tests own no DMA, so they can safely
discard old reservations after stop.

### Descriptor last-close cases

The following cases use the real `FileDescriptor` and `FileDescriptorTable`:

- `descriptor_raii_ownership`: copy construction, assignment over a different
  file, same-file assignment, self-assignment, and scope destruction. An
  instrumented `OpenFile` records hook and destruction counts outside the object.
  Retained strong references establish that the one-time hook precedes object
  destruction.
- `descriptor_table_lifecycle`: retained `get()` references, resize through a
  high-numbered duplicate, same-fd and same-file replacement, different-file
  replacement, `copy_from()` into a fresh child, close-on-exec flag inheritance,
  unflagged duplicate survival, final close, repeated close, and repeated destroy.
- `descriptor_table_teardown_and_limits`: implicit table destruction, final
  flagged close on exec, a full `MAX_FDS` table, `EMFILE` without acquiring or
  closing the rejected candidate, and successful installation of that candidate
  into a fresh table. Terminal objects are never reinstalled.
- `audio_file_last_descriptor_close`: mapped-user writes fill the queue, a
  consumer retains a lease, and a retained `get()` reference starts both a
  capacity-blocked writer and a queued writer with an invalid user pointer.
  Nonfinal close-on-exec leaves playback accepting and both writers suspended.
  Final close stops playback and both writers must return `EPIPE`; the queued
  invalid pointer distinguishes the terminal-close check from user-copy failure.
  Consumer data remains valid and can complete, but the closed file cannot rearm
  even after completion. Future nonzero writes return `EPIPE`, including invalid
  pointers; zero-length writes still return zero.

All checks run in the existing single test coroutine, including on the four-CPU
harness. Pending writes are awaited before their owners and mapped-user context
leave scope. Each derived allocation has exactly one base `StrongRef<OpenFile>`
control block; raw derived pointers are used only while that base owner survives.
The older never-installed `AudioFile` tests remain unchanged.

### Exclusive-open controller cases

- `audio_controller_exclusive_ownership`: one controller rejects independent opens
  across descriptor tables with `EBUSY`, while dup and fresh-child fork copying
  share the existing reservation. It checks close-on-exec propagation, final-close
  cancellation while a retained reference survives, weak-reference expiration,
  and repeated fresh opens with accepting state, generation 1, and empty storage.
- `audio_controller_install_rollback_and_teardown`: a full table returns `EMFILE`
  on repeated attempts without leaving the controller busy. A separate table can
  then open normally. A file also outlives a scoped controller, closes normally,
  and expires after its final retained reference is released, exercising the
  cleanup callback's captured gate lifetime.
- `audio_controller_blocked_writers`: final close cancels a capacity-blocked
  writer and a queued invalid-pointer writer. The controller remains busy while
  a retained file reference survives, then admits a fresh stream that accepts PCM.

These are software-only controller tests. They do not establish DMA quiescence
or exercise simultaneous competing open calls on different CPUs.

### Audio pathname and open-flag cases

- `audio_path_matching`: exact `/dev/audio0` acceptance, every shorter prefix,
  suffixes, trailing slashes, case changes, other device names, relative names,
  and noncanonical aliases. This tests the reserved absolute-path matcher, not
  general filesystem path resolution.
- `audio_open_flags`: all supported combinations of `O_WRONLY`, `O_CLOEXEC`, and
  `O_NOFOLLOW`; rejection of read-only/read-write/invalid access modes,
  `O_DIRECTORY`, create/exclusive/truncate/append/direct/noatime flags,
  Linux's nonblocking flag, and an unknown high bit. Rejected requests must not
  install a descriptor or reserve the controller. Validation errors precede
  `EBUSY` even while another open exists. Supported opens accept mapped PCM,
  forward close-on-exec behavior, cancel on final close, and release admission
  only after retained file references disappear.

These cases directly call `matches_path()` and `open_with_flags()`. They do not
execute `copy_path()` or the `OPEN`/`OPENAT` dispatcher. In particular, the
existing dispatch-level `O_CREAT | O_DIRECTORY` check can reject a request before
it reaches the helper; these tests do not establish syscall error precedence.

## Current results

**The expanded suite passes against the current production headers**, including
`AudioOpenController`, pathname matching, and flag-aware open handling. Only the
test source and this documentation were changed for this test addition; no
production code was edited and no preview overlay was used.

The last-close audio test only issues a recovery stop if its stopped-state check
already failed. It does not issue an extra stop on the success path, so a missing
last-close wakeup cannot be hidden by test cleanup.

Validation command:

```sh
make -f tests/audio/Makefile -j4 run QEMU_TIMEOUT=45
```

GCC 14 built the kernel without a preview overlay. Both guests passed all
**3,345 checks** and reached normal scheduler shutdown without a timeout.
The command returned zero.

```text
SMP=1: PASS (qemu_status=1, timeout=False, checks=3345, failures=0)
SMP=4: PASS (qemu_status=1, timeout=False, checks=3345, failures=0)
```

Artifacts:
`build/playback-state-tests/run-20261129T014352Z-dat6_yuu/`.

The production include cycle is resolved. Source inspection confirms one shared
controller in `syscall.cc`, audio pathname dispatch after successful `copy_path()`
and before filesystem lookup, and an `AUDIO` branch in `WRITE` before
`buffered_io()`. The build compiles and links those paths, but the direct helper
and virtual-call tests do not execute them or establish syscall integration.

The earlier overlay under `build/audio-file-preview/` remains separate.
It is not needed for this passing run.

`--build` selects both the image and artifact directory; its default remains
`build/playback-state-tests`. Each runner invocation creates a unique
`run-<UTC time>-<suffix>/` directory with serial logs, QEMU diagnostics, exact QEMU
commands, and `results.json`. The runner checks the guest's core count, summary,
shutdown marker, and QEMU status. QEMU status 1 is normal here: the kernel writes
zero to `isa-debug-exit`. That status alone does not mean the tests passed.

## Limits

These tests cover reservation accounting, fixed- and variable-length PCM copies,
unaligned kernel and mapped-user input, user-range and frame-length validation,
real user-copy fault recovery, partial-write retries, valid frame counts, queue
order, ticket validation, consumer leases, writer cancellation, virtual audio-file
contracts, serialization, generation isolation, playback ownership, descriptor
RAII and table lifecycle, last-FD-close cancellation, exclusive-open admission,
failed-install rollback, controller cleanup lifetime, exact audio path matching,
and open-flag validation. They do not test actual `OPEN`/`OPENAT` or `WRITE`
dispatch, the `buffered_io` bypass, user-path copying, relative path resolution, real
userspace syscall entry, a current process/TCB, demand paging, thread death during
copy (`ESRCH`), concurrent user mapping changes, address-space teardown, DMA safety,
audio hardware, driver completion, or playback timing.

The SMP results show behavior for the tested schedules, not proof of race
freedom. Readiness checks verify observable blocking and completion, not every
internal Event trigger or scheduler wakeup. The public interface does not expose
copies in progress or the private `FILLING` state. These tests do not assert those
internal transitions.
