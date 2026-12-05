# Minecraft on the Kernel: Class Project Plan

Goal: a class-wide effort in which each group owns one piece, so that an unmodified Linux Java runtime can run Minecraft on this kernel under QEMU.

Status of sources: the kernel facts come from reading the repo (nothing was booted). The JVM and Minecraft requirements come from background knowledge. The planned online research was cancelled, so every item marked **(unverified)** should be confirmed, ideally by running the real binary and watching which syscall fails first.

## Strategy

- The kernel needs no libc. The JVM and its libc (glibc or musl) are user-space files that run on top of the syscall interface. Take an existing Linux x86-64 JRE and put it on the disk image. Do not port or write a libc. `user/libc` exists only for course test programs.
- The work is to make the kernel behave the way glibc and HotSpot expect: syscalls, process-startup state, signals, `/proc` and `/dev`.
- Use the **Zero (interpreter-only) HotSpot** and an **older Minecraft on Java 8 (1.5 to 1.12)** as the lightest target **(unverified)**. Current Minecraft needs Java 17 or 21.
- Milestones (each is demoable):
  1. A static Linux "hello world" (built with musl or glibc, unmodified) runs.
  2. A static or dynamic C program using threads, signals and files runs.
  3. The JVM prints "Hello".
  4. A headless Minecraft server starts (needs the network group).
  5. The client renders (needs the graphics and input groups).
- Use failure-driven development: run the real binary, see which syscall or feature fails, and file it to the owning group. This is faster than reading code.

## Current kernel baseline (from the repo)

| Area | What exists | Main files |
|---|---|---|
| ABI | Linux x86-64 syscall numbers and registers, `-errno` returns, `syscall`/`sysret`. 34 syscalls. The rest return `-ENOSYS`. | `kernel/syscall.cc`, `kernel/syscall.h` |
| Threads | `clone3` threads only (`CLONE_VM\|SIGHAND\|THREAD`, plus `SETTLS`, `PARENT_SETTID`, `CHILD_CLEARTID`). SMP with a timer-driven user-mode quantum. | `syscall.cc`, `pcb.cc` |
| Futex | WAIT and WAKE only, no timeout. | `syscall.cc` |
| Signals | Only 2, 7, 10, 11, 14 and 15. Linux-style rt frame, `sigreturn`, and SIGSEGV with `si_addr` from page faults. | `pcb.cc`, `pcb.h`, `vmm.cc` |
| Memory | CoW fork, demand paging, file-backed and shared mmap, partial munmap. The 64 KiB main stack is fixed. The kernel heap is a static 6 MiB. | `kernel/memory/vmm.cc`, `vmm.h`, `system_main.cc` |
| ELF | Static `ET_EXEC`, `PT_LOAD` only. The auxv is empty. | `kernel/structures/elf.cc`, `pcb.cc` (initial stack) |
| FS | ext2 on a 16 MiB RamDisk (ivshmem BAR). It supports file create, read, write, truncate and append. It has no mkdir, unlink, rename, stat or getdents, and file sizes are 32-bit. | `kernel/filesystem/ext2.*`, `block_io.cc`, `io/ramdisk.cc`, `Makefile` |
| Devices | Serial (COM1 and COM2), PCI enumeration, PIT and LAPIC timer. No NIC, display, keyboard or audio. | `kernel/io/*` |
| Time | `nanosleep` and `alarm` only. Nothing exports wall-clock time. | `syscall.cc`, `system_main.cc` |

## Groups

Owners are listed by subsystem. A syscall is owned by whoever owns the subsystem behind it.

### 1. Syscall and Signal Compatibility (kernel side)

**Scope:** The generic syscalls and process and thread semantics that glibc and HotSpot need at startup and during normal running.

**Syscalls (generic leftovers):**
- Startup and threads: `arch_prctl` (`ARCH_SET_FS`/`GET_FS`), `set_tid_address`, `set_robust_list`, `rseq` (return `ENOSYS`; glibc tolerates it), `tgkill`, `tkill`, old `clone` (glibc may use `clone3` first and fall back).
- Signals: `rt_sigprocmask`, `sigaltstack`, `rt_sigpending`, `rt_sigsuspend`. Extend `rt_sigaction` to the signals HotSpot installs (SEGV, BUS, FPE, ILL, PIPE, USR2, QUIT, CHLD) and to the flags `SA_ONSTACK`, `SA_NODEFER`, `SA_RESETHAND`. **(unverified)**
- Futex: timeouts, `FUTEX_WAIT_BITSET`, `FUTEX_REQUEUE`/`CMP_REQUEUE`, `WAKE_OP` (used by `pthread_cond_*`).
- Time and info: `clock_gettime` (`CLOCK_REALTIME`, `MONOTONIC`, `*_CPUTIME_ID`), `gettimeofday`, `clock_getres`, `clock_nanosleep`, `uname`, `sysinfo`, `getrandom`, `getrusage`, `times`.
- Process info and limits: `getuid`/`geteuid`/`getgid`/`getegid` (return 0), `prlimit64`/`getrlimit`/`setrlimit` (report an 8 MiB stack, a large `NOFILE`), `sched_getaffinity`, `sched_setaffinity` (stub), `sched_getparam`, `sched_setscheduler` (stub), `prctl` (stub, `PR_SET_NAME`), `umask`.
- File-descriptor basics: `fcntl` (`F_GETFD/SETFD/GETFL/SETFL/DUPFD`), `dup`, `dup2`, and `dup3` with `oldfd == newfd`.
- Errno: extend the list in `syscall.h` (`ENOMEM`, `ENOTSUP`, `ENOTTY`, `EPERM` and others).

**Kernel work beyond syscalls:**
- Raise #DE (SIGFPE) and #UD (SIGILL) from the IDT as signals instead of panicking.
- Fill `uc_stack`, and the `err` and `trapno` fields in the ucontext. HotSpot's SEGV handler reads the ucontext.
- Per-thread signal delivery (`tgkill`), and wake sleeping futex and nanosleep waits when a signal arrives (`EINTR`).
- `SA_RESTART` semantics.

**General files:** `kernel/syscall.cc`, `syscall.h`, `pcb.cc`, `pcb.h`, `kernel/memory/vmm.cc` (fault to signal path), the IDT and interrupt setup.

**What user mode needs from it:** libc init completes (TLS, tid, rlimits, time). HotSpot's signal-based null checks and safepoints, `pthread_cond_timedwait`, and thread suspend and resume via `pthread_kill` all work.

### 2. ELF and Dynamic Loading

**Scope:** Run dynamically linked executables and load shared libraries. `libjvm.so`, `libjava.so` and the LWJGL natives are all shared objects. A fully static JVM avoids this for the JVM only.

**Kernel work:**
- Accept `ET_DYN` (PIE and `.so`) with a load bias.
- Honour `PT_INTERP`: map the interpreter (`ld.so`) too and enter at its entry point.
- Handle `PT_TLS` and `PT_GNU_STACK`. Respect per-segment `p_flags` for W^X instead of RWX for everything. This needs the VM group's `mprotect`.
- Populate the auxv: `AT_PHDR`, `AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_BASE`, `AT_ENTRY`, `AT_RANDOM` (16 random bytes), `AT_UID/EUID/GID/EGID`, `AT_SECURE`, `AT_CLKTCK`, `AT_HWCAP`, `AT_EXECFN`, and optionally `AT_SYSINFO_EHDR`. Without a vDSO, glibc falls back to the real syscall.
- Use `execve` with a real argv and envp, not just `/sbin/init`.

**Not kernel work:** relocation processing itself, `dlopen` and `dlsym`. These are done by glibc's or musl's `ld.so` in user mode once the kernel provides `mmap`, `mprotect`, `open`, `read` and `fstat`.

**General files:** `kernel/structures/elf.cc`, `pcb.cc` (initial stack builder), `vmm.cc`.

**What user mode needs from it:** `ld.so` starts, finds its own program headers through the auxv, and maps the libraries listed in `DT_NEEDED`. The disk image must contain `ld.so`, `libc.so`, `libm.so`, `libpthread.so`, `libdl.so`, `libstdc++.so` and so on, and this group owns assembling it.

### 3. Virtual Memory

**Scope:** The memory behaviour HotSpot's allocator, heap and thread stacks rely on.

**Syscalls:**
- `mprotect`: stack and heap guard pages, JIT code-cache or polling pages, and reserve-then-commit heaps. It must handle splitting and merging VMAs and update PTEs and TLBs (the shootdown IPI already exists in `tlb.cc`).
- `madvise` (`MADV_DONTNEED`, `MADV_FREE` and `MADV_HUGEPAGE` can be accepted as no-ops).
- `brk` (or return a consistent error that glibc handles).
- `mremap` (glibc realloc uses it).
- `mmap` flags: ignore or implement `MAP_NORESERVE`, `MAP_STACK`, `MAP_GROWSDOWN`, `MAP_FIXED_NOREPLACE`, `MAP_POPULATE` and `MAP_HUGETLB`. Today any unknown bit gives `EINVAL`. Return `ENOMEM` and `ENODEV` instead of everything collapsing to `EINVAL`.
- `mincore` and `mlock` as stubs.

**Kernel work:**
- Support `PROT_NONE` VMAs (reserve a big virtual range without committing).
- A larger, growable main stack, or a stack set up by `execve` at a size from `RLIMIT_STACK` (currently a fixed 64 KiB).
- Top-down mmap layout. Today it is first-fit from the bottom.
- Handle out-of-memory without panicking (return `ENOMEM`).
- Raise the 6 MiB kernel heap and the 32-entry fault table. Raise QEMU's 128 MB to at least 1 to 2 GB (`QEMU_MEM` in the `Makefile`). A swapfile is optional and only matters if RAM runs short.
- `uint16_t` frame refcounts may matter for heavily shared pages.

**General files:** `kernel/memory/vmm.cc`, `vmm.h`, `physmem.cc`, `tlb.cc`, `syscall.cc`, `system_main.cc`, the `Makefile`.

**What user mode needs from it:** HotSpot reserves its Java heap and code cache with `PROT_NONE` `mmap` and commits with `mprotect`. It puts guard pages on thread stacks. glibc `malloc` uses `mmap`, `madvise` and `mremap`.

### 4. Filesystem, `/proc` and `/dev`

**Scope:** The file operations the JVM and Minecraft need, enough disk space for a JRE plus the game, and the pseudo-filesystems.

**Syscalls:**
- Metadata: `stat`, `fstat`, `lstat`, `newfstatat`, `statx` (glibc may use any), `access`, `faccessat`.
- Directories: `getdents64`, `mkdir`, `rmdir`, `unlink`, `rename` (and `renameat`), `readlink`, `symlink`, `link`, `chmod`, `fchmod`, `utimensat`.
- File I/O: `pread64`, `pwrite64`, `readv`, `writev`, `ftruncate`, `fsync`, `fdatasync`, `flock` (the JVM locks files), `ioctl` for the terminal (`TIOCGWINSZ`, `TCGETS`, so `isatty` works).
- Open flags: honour the mode argument in `open` and set the type correctly.

**Kernel work:**
- ext2: directory create, remove and rename, and making directory entries writable. `Node::get_type` already exists but no syscall exposes it.
- 64-bit file sizes (`size_high` and 64-bit offsets). Today `read` and `write` use `uint32_t` offsets.
- Disk capacity: the RamDisk is 16 MiB (`RAMDISK_BYTES`). A JRE is roughly 200 MB or more, and Minecraft's jar and assets are hundreds of MB **(unverified)**. Either enlarge the ivshmem image or add a virtio-blk driver. Persistence across reboots is optional.
- Use `fd` types beyond `SEEKING`, `CONSOLE` and `PIPE`: add a device or pseudo-file type (see below).

**`/dev`, and why:**
- `/dev/null` and `/dev/zero`: libc, the JVM and shell redirection open them.
- `/dev/urandom` and `/dev/random`: the JVM seeds `SecureRandom` from them. Java's default `securerandom.source` is `file:/dev/random` (and `/dev/urandom` on many builds), and a missing file or a blocking read makes startup or the integrated server hang **(unverified)**. Provide `getrandom` too.
- `/dev/tty` and `/dev/console`: terminal checks.
- `/dev/shm` or a tmpfs `/tmp`: the JVM creates `/tmp/hsperfdata_<user>` (disable with `-XX:-UsePerfData`) and Java uses `/tmp` for temp files.
- Later, from other groups: `/dev/fb0` (graphics), `/dev/input/*` (input), `/dev/snd/*` or `/dev/dsp` (audio).

**`/proc`, and why (read by HotSpot and glibc) (unverified):**
- `/proc/self/maps`: HotSpot walks it to find the primordial thread's stack bounds and to check for overlap before mapping.
- `/proc/self/stat`: process and thread start information; HotSpot's stack-size query on the primordial thread reads it.
- `/proc/meminfo`: HotSpot sizes the default heap (`MaxHeapSize`) from physical memory.
- `/proc/cpuinfo` and `/proc/self/status`: CPU features and thread counts. glibc and HotSpot also use `sysconf(_SC_NPROCESSORS_ONLN)`, which reads `/sys/devices/system/cpu/online` or `sched_getaffinity`.
- `/proc/self/cgroup`, `/proc/self/mountinfo` and `/sys/fs/cgroup`: container detection. If absent, HotSpot just proceeds as not containerised, so they may only need to return `ENOENT`.
- `/proc/self/exe` and `/proc/self/fd`: used to find `JAVA_HOME` from the launcher and by some library code.
- `/proc/sys/vm/max_map_count`: read by some tools.

**How it fits the existing architecture:**
- Path lookup goes through the ext2 `Node` walk, and `open` produces an fd of type `SEEKING`, `CONSOLE` or `PIPE` (`pcb.h`). Add a small pseudo-filesystem layer: a path-prefix check for `/proc` and `/dev` ahead of the ext2 walk, with node types that implement `read`, `write` and `stat` in kernel code.
- `/proc` files can be generated on `open` into a kernel buffer (a snapshot), then served through the normal seekable `read` path. `/proc/self/maps` is built by walking the VMA list in `vmm.cc`.
- `/dev/null`, `/dev/zero` and `/dev/urandom` become simple fd types, close to how `CONSOLE` is handled. Random bytes can come from the TSC or `rdrand` (poor man's, fine for a class project).
- Keeping all of this out of ext2 means no disk changes. Alternatively, the disk image can contain empty placeholder files, but the contents must still come from the kernel.

**General files:** `kernel/filesystem/ext2.h`, `ext2.cc`, `block_io.cc`, `io/ramdisk.cc`, `syscall.cc`, `pcb.h` (fd types), plus a new pseudo-fs source file, and the disk-image rules in the `Makefile`.

**What user mode needs from it:** The JVM and libraries open, read, stat and list files and directories. Minecraft creates `.minecraft/` trees, logs and saves. The classpath scanner and `ZipFile` need `fstat`, `pread`/`mmap` and `getdents`.

### 5. Network

**Scope:** A NIC driver, a TCP/IP stack and the BSD sockets API. This is needed even for single-player: the integrated server binds localhost, and a headless server needs real network access.

**Syscalls:**
- Sockets: `socket`, `bind`, `listen`, `accept`/`accept4`, `connect`, `sendto`, `recvfrom`, `sendmsg`, `recvmsg`, `shutdown`, `getsockname`, `getpeername`, `setsockopt`, `getsockopt`, `socketpair`.
- Multiplexing: `poll`, `ppoll`, `select`, `pselect6`, `epoll_create1`, `epoll_ctl`, `epoll_wait`, `eventfd2`. Java NIO uses `epoll` and also a wakeup pipe or eventfd. `pipe2` already exists.
- Options and flags: `fcntl` with `O_NONBLOCK`, and `MSG_*` flags.
- Name resolution: DNS is in user space (libc `getaddrinfo` reads `/etc/resolv.conf`, `/etc/hosts` and `/etc/nsswitch.conf`), so the disk image needs those files.

**Kernel work:**
- A virtio-net driver (the simplest under QEMU) on top of the existing PCI enumeration. Interrupts are currently only LAPIC, so this needs IOAPIC or MSI setup, or polling.
- Layers: Ethernet, ARP, IPv4, ICMP, UDP, TCP, a loopback device (required for the integrated server), and DHCP or static configuration. QEMU user-mode networking provides a gateway and DNS.
- A socket fd type next to `SEEKING`, `CONSOLE` and `PIPE`, with blocking and non-blocking I/O built on the existing coroutines and futex-style wait queues.

**General files:** new `kernel/net/*`, `kernel/io/pci.cc`, `syscall.cc`, `pcb.h`, the interrupt setup, and the QEMU flags in the `Makefile` (add `-netdev`/`-device virtio-net-pci`).

**What user mode needs from it:** Java sockets, `NIO` selectors, `getaddrinfo`, and a loopback so the client can talk to its own integrated server.

### 6. Graphics and Input

**Scope:** Show frames and read the keyboard and mouse. Possibly split into two groups (display and input).

**Syscalls and interfaces:**
- Display: a framebuffer device (`/dev/fb0`) with `ioctl` (`FBIOGET_VSCREENINFO`, `FBIOGET_FSCREENINFO`) and `mmap` of the framebuffer, or a simpler custom interface. Limine can provide a linear framebuffer.
- Input: `/dev/input/event*` (`evdev`) or a simpler keyboard and mouse stream, readable with `read` and `poll`/`epoll`. A PS/2 driver is the simplest under QEMU, and USB HID is more work.
- Terminal: `ioctl` for the console (`TCGETS`/`TCSETS`), if text mode is also wanted.

**User-mode side (this group does have user-mode work):**
- Minecraft needs OpenGL through LWJGL, which loads native `.so` libraries via JNI. Options: (a) a software GL implementation such as Mesa `llvmpipe`, which is huge; (b) a small shim that implements the subset of GL calls LWJGL makes (old Minecraft uses fixed-function GL 1.x and 2.x), drawing into the framebuffer; (c) a replacement LWJGL native library. Option (b) or (c) is the realistic path **(unverified)**.
- A window layer: LWJGL 2 calls into native X11 or GLX. A fake or minimal windowing layer, or a replacement for the LWJGL display natives, is needed.

**Audio (paired with this group):** Minecraft uses OpenAL through LWJGL. The minimal path is a virtio-sound or AC97/HDA driver plus a replacement `libopenal` that mixes to it, or a null audio device so the game runs silently first. Silent is a good first milestone.

**General files:** new `kernel/io/` drivers (framebuffer, PS/2 or USB), `syscall.cc` (`ioctl`), `pcb.h` (device fd types), the interrupt setup, QEMU flags in the `Makefile`, plus user-space GL and window shims.

**What user mode needs from it:** pixels on screen, key and mouse events, and a GL implementation that LWJGL's natives can bind to.

### 7. JVM Bring-up (user-mode group)

**Scope:** Get a JVM running and keep a running list of what it needs from the kernel. This is the only mainly user-mode group, and it drives the others.

**Work:**
- Choose and obtain a binary: a distro or Adoptium Java 8 JRE (full HotSpot with JIT, which needs `mprotect` on JIT pages) or a Zero build (`--with-jvm-variants=zero`, interpreter only, no JIT, slower but fewer dependencies) **(unverified)**. Starting with the Zero build is the lowest-risk path.
- Assemble the disk image: the JRE tree (`lib/modules` or `rt.jar`, `libjvm.so`, `libjava.so`, `libzip.so`, `libnio.so`, `libnet.so` and others), the libc and loader files, `/etc` files, and Minecraft's jar and assets.
- Run under QEMU, then `strace`-equivalent: add a kernel debug option that logs every syscall and its result (including `ENOSYS`) to the debug serial port (COM1). Use this as the main tool for everyone.
- Triage each failure and file it to the owning group. Test programs go in `user/` and `<id>.dir/`.
- Pass flags to reduce requirements: `-Xint` (interpreter), `-XX:-UsePerfData`, `-Xss`, `-Xmx` sized to RAM, `-Djava.security.egd=file:/dev/urandom`, `-Djava.awt.headless=true` for the server. **(unverified)**

**Minimum syscall set to expect on JVM startup** (typical from `strace java -version`; **unverified**, confirm with the log above): `execve`, `brk`, `arch_prctl`, `set_tid_address`, `set_robust_list`, `rseq`, `mmap`, `mprotect`, `munmap`, `openat`, `read`, `pread64`, `fstat`/`newfstatat`, `close`, `readlink`, `access`, `getrandom`, `prlimit64`, `rt_sigaction`, `rt_sigprocmask`, `sigaltstack`, `clone`/`clone3`, `futex`, `gettid`, `getpid`, `tgkill`, `sched_getaffinity`, `sched_yield`, `clock_gettime`, `nanosleep`/`clock_nanosleep`, `uname`, `sysinfo`, `getdents64`, `lseek`, `ioctl`, `fcntl`, `dup`, `pipe2`, `exit_group`.

**Added at runtime by Minecraft, beyond the JVM itself** (**unverified**): network calls (group 5), `epoll`, file creation and directories (group 4), graphics and input device I/O (group 6), and many threads (`clone`, `futex`, `tgkill` heavy use).

### 8. Integration and Test

**Scope:** Shared infrastructure so groups can work in parallel.

- The syscall-trace debug option (above), and a `make` target that boots a chosen test image.
- A set of small static C test programs, one per feature (`mprotect` guard page faults, `clock_gettime`, thread and futex stress, signal handler with `sigaltstack`, `getdents`, socket loopback). This lets each group test without waiting for the JVM.
- CI that boots QEMU per test and checks serial output (the repo's `run_qemu` and `make test` already do this).
- Documentation of interfaces: fd types, pseudo-fs registration, device driver API, and syscall ownership.
- Shared disk-image build, so one command produces an image with the JRE, libc, `/etc` files and the game.

## Risks

- HotSpot's startup reads many kernel-provided details (`/proc`, stack bounds, signal frames). Expect a long tail of small failures.
- The signal path (SIGSEGV and ucontext fidelity) is the riskiest kernel item for HotSpot.
- Dynamic linking blocks both the JVM and LWJGL natives, so group 2 is on the critical path.
- Memory: the default 128 MB of RAM and 6 MiB kernel heap are far too small.
- Graphics: a GL path for Minecraft is the largest user-mode unknown. Plan a silent, headless server milestone first.
- Current Minecraft needs Java 17 or 21, which is much heavier than 1.12 on Java 8.

## Open questions

- Confirm the JVM and Minecraft syscall list with real runs (online research was cancelled).
- Decide the Java and Minecraft version targets.
- Decide whether to enlarge the ivshmem disk or write a virtio-blk driver.
- Decide the GL strategy (shim versus Mesa).
