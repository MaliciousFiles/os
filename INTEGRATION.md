# Integration notes

PRs 1–7 were integrated and published to `main` at `8b3ecfd` after approval.
Commands, test observations and the per-PR kernel checklist are in
[TESTING.md](TESTING.md). This is not a claim that Minecraft or a Linux JVM runs.

## Integrated revisions

Repository: `MaliciousFiles/os`. Fixed pre-integration `main`:
`807f9d105cfdc240787a49caca032b9213ba4bce` (`update .gitignore`).
These are the source revisions integrated, not necessarily current PR tips.

| PR / subsystem | Integrated source commit | Merge commit |
|---|---|---|
| [1](https://github.com/MaliciousFiles/os/pull/1) Input | `9b3d9b50884c317a6595eb3b94f9d769b26d8888` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` (via PR2) |
| [2](https://github.com/MaliciousFiles/os/pull/2) Graphics | `eb8ba6f0b781864918403aad394bbda7f02cdca7` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` |
| [3](https://github.com/MaliciousFiles/os/pull/3) ELF | `40fc8dd62dd63cefa672568a8533f76ca2c49191` | `7bcee30ffd3cd78852e82b40bade5712c7214223` |
| [4](https://github.com/MaliciousFiles/os/pull/4) VM | `33c3c7f004f03f70ecffce7af0a283c81d8b02bb` | `3e7dbee60a36c4be709a5a3a7ee20a343bbecaab` (via PR2) |
| [5](https://github.com/MaliciousFiles/os/pull/5) Audio | `790c8295bbcefefb419c6e77e271a2753d9ac1d4` | `ed420b5d3f8c81bdc154a089345e5e763dc2fe10` |
| [6](https://github.com/MaliciousFiles/os/pull/6) Syscalls/signals | `94b759754db33c2aa78be70fdc188f71092d2aee` | `a5e5448c78066e3ee4d95ac67abbfe992b9fbe3d` |
| [7](https://github.com/MaliciousFiles/os/pull/7) Networking | `9d7c484152da07d5c1b0266db80e50d8d2ba8d11` | `91a6051a2268ef561b81cc035f2325d0335fe93f` |
| [8](https://github.com/MaliciousFiles/os/pull/8) Filesystem | `40cd3cb809faa81dcc1b667ccf28833f2225144d` | `df680244e0ee0e5d5ad71251515b1d92b60e0fad` |

PR8 integration started from local/remote `main`
`d30bc5a032bb1169f9b585f20a5d0f02e9eb65e3` (`organize tests`). It is local;
JVM/JRE-image work is still not supplied. Integration follow-ups are separate
commits; PR branches were not
modified. For later updates, fetch the PR and compare against its source SHA:

```sh
git fetch origin refs/pull/7/head:refs/remotes/origin/pr/7
git diff 9d7c484152da07d5c1b0266db80e50d8d2ba8d11 origin/pr/7
```

Inspect rebased histories before applying updates; do not overwrite integration
fixes by blindly replacing files with upstream versions.

## Merge order and per-PR changes

Merge order: **PR2 (already includes PR1 and PR4), PR3, PR6, PR7, PR5**.
Merge history is retained; subsequent integration commits reconcile shared
interfaces. The notes below cover both merge resolutions and follow-up fixes.

Integration follow-up commits:

| Commit | Purpose |
|---|---|
| `614dc1c` | Shared IOAPIC, separate device vectors, input generic poll and interruptible reads |
| `264f5fc` | `WaitingThread` on `SignalWait`, separate callback timers retained |
| `78185e0` | Remaining Event audit/conversions and shared randomness/ELF ASLR policy |
| `c35661a` | Default devices, ramdisk sizing, VNC, honest test results and integration regression |
| `c62531a` | PR8 audio/VM/descriptor-limit compatibility, shared randomness, unchanged fixture relocation and integration regression |

### PR1 — Input

- Replaced its private IOAPIC register access with PR5's shared IOAPIC module.
  PS/2 now uses vector `0x41`; AC97 retains `0x40`.
- Replaced the input-only implementation of syscall 7 with PR7's generic
  `poll`. `InputFile::poll_mask` and PS/2 listener notifications now support
  both `poll` and `epoll` instead of periodic input-only checks.
- Removed its duplicate libc `poll` wrapper and `SYS_poll` definition in favor
  of PR7's `user/libc/poll.c` and header.
- Moved input nonblocking state to `OpenFile` so `fcntl`, duplicate descriptors,
  and reads use the same flag.
- Converted user-facing input reads to `SignalEvent` and `EINTR`. Kept the
  internal raw-byte worker's noninterruptible Event and the unrelated
  `PS2::Event` decoded-data structure.

### PR2 — Graphics

- Retained its graphics syscalls, presentation lock, framebuffer setup,
  user-space graphics code, ClassiCube sources, and demos.
- Unioned `.gitignore` entries rather than losing another group's exclusions.
- Enlarged the shared ramdisk to accommodate the Bad Apple demo instead of
  deleting its data. Headless testing still exposes the VGA framebuffer and
  PS/2 devices; `QEMU_DISPLAY` controls only the host display backend.

### PR3 — ELF and dynamic loading

- Kept its parse/map loader, interpreter support, auxv and initial-stack builder.
- Dropped duplicate list-based `mprotect`, `split_vmm`, and PTE protection code
  in favor of PR4's AVL-tree/huge-page-aware implementation. Kept PR4's real
  `brk`, not PR3's stub. Removed duplicate constants, syscall cases, header
  declarations, and auto-merged `VMA_DENY_WRITE` handling.
- Initialized the process's heap break from the mapped main image's end in
  `startExec`, after the new loader maps it.
- Combined stack protection and ASLR with PR4's guard page and PR6's stack
  reservation/limits. Exact argument sizing is checked against `stack_soft`,
  not a second independent `E2BIG` calculation.
- Removed `kernel/structures/aslr.h`. ELF now owns the ASLR toggle and page-slide
  policy for both images and initial stacks. Hardware randomness and retries
  live only in `kernel/machine/random.*`.
- Preserved the loader's requirement for real hardware random words in
  `AT_RANDOM`: failure is still reported before destroying the old image.
  General random numbers use RDRAND with PR7's seeded SplitMix64 fallback;
  the fallback is not a cryptographic random generator.

### PR4 — Virtual memory

- Kept its buddy allocator, AVL VMAs, guard pages, `mprotect`, `brk`, and huge-page
  behavior as the canonical memory implementations.
- Ported PR6's `PhysMem::statistics` from removed free lists to
  `total_frames`/`allocated` accounting.
- Ported PR5's `allocBelow4G` onto the buddy allocator. It temporarily sets aside
  high frames, finds a low frame, and returns the high frames to the allocator;
  it does not introduce a second free list/allocator.
- Combined PTE fields: PR5's write-through/cache-disable bits occupy bits 3–4;
  PR4's accessed, large-page, global, and retained fields remain intact.
- Both internal mmap flags (`VMA_DENY_WRITE`, `MAP_KERNEL_STACK`) are stripped
  from user-supplied flags before kernel policy adds them back where appropriate.

### PR5 — Audio

- Applied functional additions to `pcb.h`, `syscall.cc`, and `syscall.h` without
  importing broad formatting changes into those shared files.
- Kept `AudioFile`, `AudioOpenController`, AC97, playback state, audio ioctl
  handling, the user-copy path, OpenAL backend, and the `/dev/audio0` open path.
- Adapted the last-descriptor hook to PR7's `fd_refs`/async `close_cleanup`.
  Dropped PR5's competing descriptor counter and
  `on_last_descriptor_closed` mechanism.
- Updated audio tests to await explicit descriptor closes. Tests of RAII,
  exec, and table destruction yield before checking deferred close cleanup.
- Preserved the duplicate-descriptor fix: assignment acquires the replacement
  before releasing the displaced descriptor. Removed PR7's explicit
  close-before-copy, which could retire `dup(fd, fd)` or a same-file replacement.
- IOAPIC initialization now happens once in `kernel_main`, not independently
  inside AC97 and PS/2. Added ISA routing to PR5's existing IOAPIC module.
- Fixed a cross-PR lifetime bug: `PCB::create` leaves init's TCB on the current
  core. `kernel_main` now clears it before its own waits so the AC97 drain after
  init exits cannot use a freed TCB through `SignalWait`.
- Playback capacity waits now use `SignalEvent` and return `EINTR` before
  reserving capacity or publishing a new period. Internal DMA lifecycle
  operations are not treated as abandonable user reads/writes.

### PR6 — Syscalls and signals

- Kept its FS+GS `arch_prctl`, `set_tid_address`, signal delivery, futex waits,
  and interruptible sleeping instead of PR3/PR7 duplicates.
- Combined its 64 MiB main-stack reservation, `MAP_KERNEL_STACK`, stack limit
  bookkeeping and fault policy with PR4's guard and PR3's ASLR/protection.
- Integrated PR7's `epoll_pwait` temporary signal mask into PR6's signal-return
  path. Uses `PCB::BLOCKABLE` under the process signal lock, not PR7's obsolete
  `PCB::SIGNALS`; restores the caller's mask or records it in the signal frame.
- Added optional deadlines to `SignalEvent::wait` so PR7's `WaitingThread`
  adapter can share the same interruptible wait list.
- Combined `ChainingHashMap::size/each` with PR7's custom-hash constructor.

### PR7 — Networking and poll

- Kept its socket stack, generic poll/epoll, eventfd, timerfd, descriptor
  lifecycle and QEMU build wrapper. Accepted its comment edits.
- Pipes combine PR6's interruptible waits with PR7's nonblocking and poll
  readiness support. Input also participates in that generic poll mechanism.
- Reimplemented `WaitingThread` as a thin timed `SignalEvent` adapter, removing
  its separate deadline list and scheduler expiry scan; callers are unchanged.
- Kept `TimerNode` separately for TCP and timerfd callbacks (no waiting thread).
  Renamed its scheduler scan to `poll_timers`; dropped PR7's duplicate
  noninterruptible `sleep_until`/`Sleeper` implementation.
- Converted Unix-stream connection/backlog, accept, receive and send waits,
  TCP handshake, accept, receive and send waits, eventfd reads/writes, and
  timerfd reads to `SignalEvent`. Interrupted sends/receives preserve bytes
  already transferred. TCP linger stops waiting on interruption; its protocol
  timers and connection cleanup remain active.
- Removed UDP's unused Event and trigger calls. UDP already waits through its
  poll watcher and the now-interruptible `WaitingThread`.
- Unioned fd types, syscalls and errno definitions while removing duplicates.

### PR8 — Filesystem

- Retained its VFS/pseudo-filesystem, ext2 namespace/metadata/writeback,
  descriptor operations, terminal ioctls, `/proc/self/{exe,maps}`, random
  devices, `getrandom`, disk-size override and syscall tracing.
- Restored PR5's GET_INFO/STOP audio ioctls as `AudioFile::ioctl` overrides
  under PR8's virtual dispatch. Kept existing audio/input special open paths;
  no device-registry migration or new infrastructure was retained.
- Adapted the audio tests to PR8's signed `OpenFile` returns, `node()` accessor
  and `write_user` entry point. Assertions and test cases are unchanged.
- Changed PR8's `flush_file` VMA scan from linked-list iteration to PR4's
  existing `vma_first`/`vma_next` tree traversal.
- Made PR8's `dup_min` obey PR6's `soft_limit`, like existing open/dup paths.
- Reused `kernel/machine/random.*` for random-device/getrandom bytes instead
  of a second PRNG. The fallback remains noncryptographic; ELF's strict
  hardware-random requirement is unchanged.
- Moved original `t0`, `t1`, `t2`, `fsdemo` fixtures to `tests/filesystem/`
  without changing their code/data/expected output. Added `integration_fs`
  for shared mmap/mprotect/fsync/proc maps, descriptor limits/shared flags,
  and random syscall/device dispatch.
- Validation: filesystem 5/5 at SMP=1/4; original regressions 19/19 at SMP=1,
  18/19 at SMP=4 (the previously observed `net_poll` datagram-order failure).
  Audio retains 3,345 checks per CPU configuration; WAV/no-device tests pass.
  Existing readiness gaps and the SMP=1 audio-exit failure are not repaired.

## Shared infrastructure decisions

- One interruptible waiter list (`SignalWait`) plus callback timers
  (`TimerNode`), not competing sleep/timeout systems.
- One descriptor-close mechanism (`fd_refs`/`close_cleanup`). Explicit `close`
  awaits cleanup; destruction/exec may defer it.
- One IOAPIC owner, initialized once; AC97 `0x40`, PS/2 `0x41`.
- One random module; ELF owns ASLR placement policy.
- Base Makefile uses PR7's custom QEMU, a power-of-two 128 MiB ramdisk, a
  30-second test timeout, VGA/PS2, virtio networking and AC97 by default.
  `QEMU_AUDIO=none` attaches the audio device with a silent host backend;
  `QEMU_AUDIO=` explicitly removes it for the negative hardware test.
  `QEMU_DISPLAY=none` is headless, not hardware removal.
- Enabled VNC in PR7's otherwise headless-only custom QEMU build. The build and
  launcher use a VNC-capable completion marker so an older installation is
  rebuilt rather than silently accepting an unavailable display backend.
  Use `QEMU_DISPLAY=vnc=127.0.0.1:1` for a viewable guest (SSH-tunnel port 5901).
- Test results now require clean kernel shutdown and reject timeouts and
  assertions, not just matching stdout. Empty expected output can no longer
  turn a hanging demo into a false pass.
- PRs 1–7 introduced no generic filesystem/device layer. PR8 now supplies its
  own VFS and virtual ioctl interface; integration adds no competing framework.
  Existing audio/input special open paths remain unchanged.

## Validation

The 19 finite regressions passed at SMP=1 and SMP=4; audio playback-state,
hardware WAV and no-device tests passed. `integration_waits` covers framebuffer
presentation, signal interruption across fd/socket/poll waits, preserved TCP
partial results and shared input flags. VNC and injected PS/2 events were also
validated with AC97 attached. Subsequent readiness probes found additional
gaps, including an SMP=1 audio-exit triple fault: see [TESTING.md](TESTING.md).
