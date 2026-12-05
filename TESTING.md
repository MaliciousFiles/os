# Kernel tests and remaining work

Commands run from the repository root after `source ../.env`. Revision hashes
and per-PR integration changes are in [INTEGRATION.md](INTEGRATION.md).

## Running tests

```sh
make -s test                                      # 19 finite regressions
make -s test TESTS_DIR=tests/filesystem            # PR8 originals + integration_fs
make -s -C user                                   # rebuild their user binaries
python3 tests/minecraft/run.py --smp 1 4           # seven per-PR probes + regressions
make -s -f tests/audio/Makefile -j4 run            # playback-state tests
make -s -C tests/audio/hardware run               # WAV capture + no-device test
```

Fixtures live in `tests/{regression,demos,input,audio,minecraft,filesystem}`. Top-level
`make` uses prebuilt user binaries; rebuild changed sources with `user/Makefile`.
For one binary: `make -s -C user ../tests/regression/integration_waits.dir/sbin/init`.
Keep `build` symlinked into `/tmp/opencode`; images/logs go there.

The Minecraft runner rebuilds its probes, injects QMP input, and stages a real
glibc PIE/TLS shared library using `/usr/bin/gcc` and `ldd`. Use the runner for
input/ELF tests, not bare `.test` targets. `--probes-only` skips regressions.
Expected outputs require the requested behavior: missing features remain FAIL;
DEFER means untested. Timeouts/assertions/missing kernel shutdown also fail.

Latest report: `build/tests/minecraft/REPORT.md`; archived logs, diffs, source/
kernel hashes and dynamic dependencies: `build/tests/minecraft/runs/<timestamp>/`.

## Observed results

Audited with default devices, 128 MiB RAM, SMP=1 and SMP=4. All 19 original
regressions passed at both CPU counts; playback-state tests passed 3,345 checks
at each count; hardware WAV/no-device tests passed. Final audit run:
`build/tests/minecraft/runs/20261203T233428.928296Z/`.

| PR | Passing coverage | Outstanding observations |
|---|---|---|
| 1 Input | read/nonblocking flags, poll/epoll, injected keyboard/mouse/wheel | Edge cases below unverified |
| 2 Graphics | Both formats, full/dirty presentation, argument rejection | Pixel correctness unverified |
| 3 ELF | argv/envp, PIE/interpreter, dlopen/dlsym, real-glibc pthread/TLS | `AT_HWCAP` absent |
| 4 VM | reserve/commit/guard/DONTNEED, RW→RX execution | Advice/remap/locking gaps below |
| 5 Audio | PCM, dup/close, STOP/reopen | SMP=1 post-init triple fault; SMP=4 clean |
| 6 Syscalls | TLS/threads, alt-stack/trap contexts, restart, basic clocks/limits | Missing calls below |
| 7 Network | Nonblocking TCP loopback, epoll, eventfd, options, EOF | `ppoll/select/pselect6` absent |

Earlier parallel `make test -j4` failed `net_poll`'s ordered-datagram check;
individual and serial reruns passed. No retry hides that failure.

PR8 validation: original `fsdemo/t0/t1/t2` and `integration_fs` pass at SMP=1/4;
audio remains 3,345/3,345 checks at SMP=1 and SMP=4, and hardware WAV/no-device
tests pass. The SMP=4 general suite currently reports 18/19: the same
`net_poll` ordered-datagram failure also appeared serially. SMP=1 passes 19/19.
Readiness probes confirm PR8 resolves `getrandom`, `dup`, `dup2`, `F_DUPFD`;
the other previously recorded gaps and SMP=1 audio-exit failure remain.
Logs are retained
under `build/fs8-validation/`; no networking fix or automatic retry was added.

## Per-PR kernel checklist

**Missing** = observed absent/unsupported. **Bug** = observed failure.
**Verify** = implemented but incompletely tested, not a request to reimplement.
Scope follows `MINECRAFT.md`, now including PR8. Some missing calls permit
libc fallbacks; this list does not assert every item blocks the selected JVM.

### PR1 — Input

- [ ] **Verify:** `read(/dev/input0)` short-buffer/partial-record semantics and multiple-reader behavior.
- [ ] **Verify:** `read`/`poll`/`epoll_wait` wake on modifiers, repeats, all mouse buttons and wheel events.
- [ ] **Verify:** queue overflow does not leave keys/buttons permanently pressed; PS/2 IRQ `0x41` works alongside AC97 `0x40`.

### PR2 — Graphics

- [ ] **Verify:** `graphics_present`/`graphics_present_rect` copy correct BGRA/RGBA pixels with padded stride and rectangle boundaries.
- [ ] **Verify:** presentation serializes concurrent callers; invalid user buffers return `EFAULT` without kernel faults.

### PR3 — ELF / exec

- [ ] **Missing:** emit CPU-appropriate `AT_HWCAP` in `execve` auxv.
- [ ] **Verify:** `AT_PHDR/PHENT/PHNUM`, `AT_BASE`, `AT_ENTRY`, `AT_EXECFN` point to the correct mapped main/interpreter data.
- [ ] **Verify:** `PT_GNU_STACK` controls stack NX; `PT_LOAD.p_flags` and `mprotect` enforce segment/RELRO permissions.
- [ ] **Verify:** malformed/overlapping ELF or interpreter mappings fail cleanly; pre-teardown exec failures preserve the old image.
- [ ] **Verify:** `AT_RANDOM` failure without RDRAND returns an exec error before destroying the old image.

### PR4 — Virtual memory

- [ ] **Missing:** `mremap` (preserve contents; support `MREMAP_MAYMOVE`).
- [ ] **Missing:** `mlock`; accept `madvise(MADV_FREE/MADV_HUGEPAGE)` per the agreed stub/implementation contract.
- [ ] **Bug/source audit:** propagate `mmap` failure as `ENOMEM`, `ENODEV` or `EACCES`, not blanket `EINVAL`.
- [ ] **Bug/source audit:** physical allocation/CoW exhaustion must not panic; bound or expand the 32-entry fault table without panic.
- [ ] **Capacity:** raise the 6 MiB kernel heap and configure `QEMU_MEM=1g` or larger for JVM tests; prevent uint16_t frame-refcount overflow.
- [ ] **Verify:** `mprotect` performs cross-core TLB invalidation, including huge-page splits and concurrently accessed mappings.
- [ ] **Verify:** `brk`, `mincore`, stack growth/guards obey `RLIMIT_STACK`; document ignored `MAP_NORESERVE/STACK/GROWSDOWN/POPULATE/HUGETLB` bits versus implemented semantics.
- [ ] **Joint PR5/PR6 bug:** preserve kernel mappings/address-space lifetime during process exit with pending audio cleanup.

### PR5 — Audio

- [ ] **Bug:** fix SMP=1 triple fault after PCM write → dup → close original → STOP → close duplicate → reopen/close → process exit.
- [ ] **Verify:** blocked `write(/dev/audio0)` handles capacity, partial writes and `EINTR` without publishing incomplete frames.
- [ ] **Verify:** final descriptor `close` cancels writers and retires DMA references safely across dup/fork/exec/exit; no use-after-free.
- [ ] **Verify:** `ioctl(GET_INFO_V1=0x80404101)` reports the fixed 48 kHz/stereo/S16_LE ABI; `STOP=0x4102` rejects subsequent writes with `EPIPE`.

### PR6 — Syscalls / signals / threads

- [x] `getrandom` supplied by PR8; random bytes share the existing random module.
- [ ] **Missing:** `clock_gettime(CLOCK_PROCESS_CPUTIME_ID/CLOCK_THREAD_CPUTIME_ID)`, `getrusage`, `times`.
- [ ] **Missing:** `futex(FUTEX_REQUEUE/FUTEX_CMP_REQUEUE/FUTEX_WAKE_OP)` with queue/count/comparison semantics.
- [ ] **Missing:** `set_robust_list` registration and owner-death cleanup; current `ENOSYS` only supplies a libc fallback.
- [ ] **Missing:** `rt_sigsuspend` with atomic temporary mask installation and restoration after `EINTR`.
- [x] `dup`, `dup2`, `fcntl(F_DUPFD/F_DUPFD_CLOEXEC)` supplied by PR8; `dup_min` adapted to existing `RLIMIT_NOFILE`.
- [ ] **Missing:** `getrlimit`, `setrlimit` wrappers over existing limits; `umask` state/previous-value return.
- [ ] **Missing:** `sched_setaffinity`, `sched_getparam`, `sched_setscheduler` (defined stub behavior if scheduling changes are unsupported).
- [ ] **Verify:** `SA_NODEFER`, `SA_RESETHAND`, `SA_ONSTACK`, `SA_RESTART`, mask restoration and thread-directed signal delivery.
- [ ] **Verify:** fault `siginfo`/`ucontext` contain correct `si_code/si_addr`, `trapno/err/cr2`, `uc_stack`, registers and FP state; `rt_sigreturn` resumes edited contexts.
- [ ] **Verify:** legacy `clone`/`clone3` preserve TLS, parent TID and child-clear-TID futex wakeups under concurrent exit.

`rseq → ENOSYS` is an accepted fallback, not an outstanding implementation task.

### PR7 — Networking / selectors

- [ ] **Missing:** `ppoll`, `select`, `pselect6`; implement timeout and temporary signal-mask semantics where applicable.
- [ ] **Bug:** reproduce/fix intermittent `recvmmsg` ordered-datagram failure in `net_poll` under parallel runs.
- [ ] **Verify:** `epoll_ctl/wait/pwait` handle edge/oneshot rearming, close/fd reuse, cancellation and atomic signal-mask changes.
- [ ] **Verify:** nonblocking `connect` completion exposes `EPOLLOUT/ERR` and correct `SO_ERROR`; TCP half-close exposes EOF/HUP/RDHUP.
- [ ] **Verify:** `sendmsg/recvmsg`, partial stream I/O, UDP truncation, `MSG_PEEK/WAITALL/DONTWAIT/NOSIGNAL`, timeouts and backpressure match Linux.
- [ ] **Verify:** TCP retransmission/keepalive and `setsockopt/getsockopt` readbacks; outbound TCP/UDP and loopback work concurrently.

### PR8 — Filesystem / pseudo-filesystems

- [ ] **Missing:** `pwrite64`, `readv`, `fdatasync`, `link/symlink`, `chmod/fchmod`, `utimensat` syscall dispatch.
- [ ] **Missing:** 64-bit file sizes/offsets; current regular-file I/O/truncate cap remains `UINT32_MAX`.
- [ ] **Stub:** `flock` and `fcntl` locks return success/no conflict without tracking ownership or waiting.
- [ ] **Missing:** `/proc/self/stat`, `/proc/meminfo`, `/proc/cpuinfo`, `/proc/self/status`, `/proc/self/fd`; only self/exe and self/maps are supplied.
- [ ] **Compatibility gap:** `/dev/input0` and `/dev/audio0` retain special open paths; VFS stat/openat/symlink access is not integrated. Return this work to the device/FS owners.
- [ ] **Verify:** shared-file `fsync`/truncate with AVL VMAs, fork and cross-core mappings; `integration_fs` covers the finite integration subset.
- [ ] **Security limitation:** `/dev/random`, `/dev/urandom`, `getrandom` fallback is not a cryptographic RNG.

OpenGL/LWJGL/window/input adapters and the OpenAL userspace runtime are separate
userspace deliverables, not missing kernel syscalls. No real JVM/game launch
has been demonstrated. IPv6, top-down mmap layout and additional interfaces
need confirmation against the chosen runtime before becoming kernel tasks.

## Audio crash reproduction

```sh
make -s -B -C user ../tests/minecraft/audio.dir/sbin/init
make -s audio.test TESTS_DIR=tests/minecraft QEMU_SMP=1 \
  QEMU_DEBUG='-d int,cpu_reset -D /tmp/opencode/minecraft-audio-smp1.trace'
```

All user checks pass, but the kernel log stops at `init exited: 0` without
`PROCESSOR SHUTDOWN`. Trace: kernel page fault → double fault → triple fault.
RIP `0xffffffff80034efc` resolves to `HandleQueue<SpinLock>::remove()` in the
audited kernel; this localizes the symptom, not the root cause.

## QEMU and interactive tests

```sh
bash qemu_build/build.sh
make -s -C user ../tests/input/input.dir/sbin/init
bash display_qemu input                            # VNC loopback port 5957
# Laptop: ssh -N -L 5957:127.0.0.1:5957 user@server; connect viewer to localhost:5957
make graphics_demo.test TESTS_DIR=tests/demos QEMU_DISPLAY=vnc=127.0.0.1:1 QEMU_TIMEOUT=300
# Laptop: ssh -N -L 5901:127.0.0.1:5901 user@server; connect viewer to localhost:5901
```

The custom QEMU 9.0.0 pins SLIRP `26be815b86e8d49add8c9a8b320239b9594ff03d`;
archives are SHA-256 checked. `COURSE_ENV` overrides `../.env`; `JOBS` defaults
to 2. Downloads/build/install/caches stay in `/tmp/opencode/qemu-build-$(id -u)`.
The launcher reuses/resumes a VNC-capable installation; rebuild after temporary
storage is cleared. It does not run kernel tests or fall back to system QEMU.
Host requirements: C/C++, Python venv/ensurepip, Ninja, pkg-config, curl, tar,
xz, sha256sum, flock and GLib/pixman headers; installed QEMU still uses host
shared libraries and includes its firmware.

`QEMU_DISPLAY=none` retains guest graphics/input. `QEMU_AUDIO=none` retains AC97
with a silent host backend; `QEMU_AUDIO=` removes it. VNC carries input/video,
not audio; this build has no GTK/SDL X11 backend. Demos may intentionally time
out; interactive input has an empty `.ok`, not an automated pass expectation.
`graphics_test` also has an existing uninitialized surface; it is not a valid
readiness regression. Existing audio API/port documentation remains with its
owning group.
