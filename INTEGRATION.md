# Integration notes

This is a local integration of PRs 1–7, not a claim that Minecraft or a Linux
JVM already runs. Exact upstream revisions and merge commits are recorded in
[INTEGRATED_GROUPS.md](INTEGRATED_GROUPS.md). The initial integration was
published to `main` at `8b3ecfd` after approval.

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
- No new device registry, generic virtual ioctl layer, filesystem,
  `/proc`, or general `/dev` infrastructure was introduced. Existing special
  audio/input open paths are retained for the later filesystem integration.

## Validation and reproduction

Builds and large generated data were kept in `/tmp/opencode/integ`, not the
home checkout. Source the course environment before builds:

```sh
source /u/mtr2462/cs439h/.env
make -s build/kernel.elf -j16
make -s -C user ../tests/regression/integration_waits.dir/sbin/init
make -s integration_waits.test
make -s -f tests/audio/Makefile -j4 run
make -s -C tests/audio/hardware run
```

The top-level Makefile uses checked-in user binaries; it does not rebuild
them. Rebuild a changed test with `user/Makefile` before running it.

Validated regression set: `vm_layout dynhello fulltest mprotect clocks
futex_timeouts jvm_clone jvm_condtimed jvm_threads jvm_tls process_info
signal_eintr http_example net_demo net_poll net_socketpair net_udp tcp`.
All 18 passed with the integrated kernel and default hardware.
Together with `integration_waits`, all 19 finite regressions passed at both
SMP=1 (one virtual CPU) and SMP=4 (four virtual CPUs), with clean shutdown.

- Audio kernel tests: 3,345 checks, zero failures at both SMP=1 and SMP=4.
- Audio hardware: tone output and captured WAV validation pass; the explicit
  no-audio-device test passes.
- `integration_waits`: eventfd read/write, poll/epoll, timerfd, Unix socket
  read/write/accept, TCP accept/read and partial `MSG_WAITALL`, UDP, input
  read/poll interruption, and input shared `O_NONBLOCK` pass.
  It also initializes a framebuffer surface and presents one frame, providing
  a finite graphics smoke test without rewriting the interactive demos.
- PS/2 monitor injection: keyboard, mouse motion/buttons, and Escape events
  arrived with AC97 attached and init exited. PR1's `.ok` is empty, so this
  interactive test's output comparison reports failure even for a correct run.
- Check debug logs for `PROCESSOR SHUTDOWN` as well as stdout: an output-only
  comparison can hide a panic after init prints its expected output. The base
  Makefile now enforces this check.
- Before the test-directory cleanup, a full `make test` also ran `demo2` (Bad Apple), `graphics_demo`,
  `graphics_test`, and `window_test`. These timed out at 30 seconds; they are
  not passing finite regressions. The old harness falsely passed the three
  with empty expected output. No demo code was removed or rewritten here.
  In particular, the source of `graphics_test` reads an uninitialized
  `graphics_surface` and loops forever; that demo needs graphics-group review.
  They now live in `tests/demos/` and are explicitly selected with
  `TESTS_DIR=tests/demos`; default `make test` runs the 19 finite regressions.
- The finite integration regression also passed using the VNC display backend.

## Remaining work (not implemented here)

The filesystem/pseudo-filesystem group and JVM bring-up group have not supplied
PRs in this batch. A working JRE/game disk image, Linux `/proc` and general
`/dev` compatibility, and real JVM/Minecraft bring-up are not demonstrated.
Graphics/input/audio demos are not proof of LWJGL/OpenGL/JVM compatibility.
Missing requirements should go back to their owning groups rather than being
silently implemented as integration infrastructure.

## Remote graphics, input, and audio

QEMU already provides virtualization; no container or replacement for SSH is
needed. After rebuilding the custom QEMU with VNC support:

```sh
# Laptop: keep this SSH connection open.
ssh -L 5901:127.0.0.1:5901 user@server

# Server: source the course environment and run in the integration tree.
make graphics_demo.test TESTS_DIR=tests/demos QEMU_DISPLAY=vnc=127.0.0.1:1 QEMU_TIMEOUT=300
```

Connect a laptop VNC viewer to `127.0.0.1:5901`. It receives graphics and sends
keyboard/mouse input. The server's VNC listener is bound to loopback only.
Interactive demos may intentionally run until the timeout and therefore do
not produce passing automated test results.

X11 forwarding (`ssh -X` or `ssh -Y`) would require a GTK/SDL QEMU build, which
this build does not provide. Neither X11 forwarding nor this VNC setup forwards
audio. The AC97 guest device is present, but the default host backend is silent.
Use the hardware WAV test for captured sound; live remote playback requires a
separate supported audio backend and tunnel, not a container.
