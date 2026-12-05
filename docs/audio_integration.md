# AC'97 playback integration

## Context

This branch combined two independently developed audio layers:

- Commit `54b1fbb` added the user-facing `/dev/audio0` contract, `PlaybackState`, safe user-copy handling, single-open lifecycle rules, ioctls, and software-only kernel tests.
- Commits `1464396` and `6527699` on `main` added PCI discovery, AC'97 codec setup, DMA32 allocation, the buffer descriptor list, IOAPIC routing, the interrupt entry point, and DMA queue submission.

Before this integration the layers did not meet. `AudioFile` queued PCM only in `PlaybackState`, while the AC'97 driver was reachable through a second `/dev/audio` special case with a different `AudioFile` implementation. The merge consequently contained two `AudioFile` class definitions, an invalid constructor call, synchronous/asynchronous initialization mismatch, and no path from accepted `/dev/audio0` data to DMA.

## Integrated data path

The resulting playback path is:

1. A process opens `/dev/audio0` with `O_WRONLY`.
2. `AudioOpenController` enforces the existing single-open and flag rules and attaches the initialized global `AC97Driver` to the new `AudioFile`.
3. `AudioFile::write()` serializes writers and calls `audio_write_from_user()`.
4. `audio_write_from_user()` validates frame alignment and the user range, copies at most one 1,024-frame period into a kernel bounce buffer, and publishes an owned period to `PlaybackState`.
5. The hardware-backed `AudioFile` takes that ready period and calls `AC97Driver::submitAudio()`.
6. The driver waits for a free DMA descriptor, copies the period into its DMA32 page, publishes the descriptor and last-valid index, and starts PCM output if needed.
7. Once the DMA copy owns the samples, `AudioFile` completes the `PlaybackState` ticket and returns the accepted byte count. A driver submission failure marks the stream failed and returns `EIO`.
8. AC'97 interrupts acknowledge completion/failure status and reclaim descriptor slots. Polling in bounded queue waits also reclaims progress, so a lost wakeup cannot block playback forever.
9. Kernel shutdown drains all queued DMA descriptors before allowing QEMU to close the WAV backend.

The userspace ABI remains fixed at 48 kHz, stereo, interleaved signed 16-bit little-endian PCM. One frame is four bytes. A write may return a short count of at most 4,096 bytes, and callers must retry the unwritten suffix.

## Specific code integrations

### User endpoint and lifecycle

- `kernel/structures/pcb.h`
  - Removed the duplicate driver-only `AudioFile` left by the textual merge.
  - Extended the lifecycle-aware `AudioFile` with an optional `StrongRef<AC97Driver>`.
  - Preserved the one-argument `PlaybackState` constructor so software tests remain hardware-independent.
  - Added the ready-period-to-DMA handoff in `AudioFile::write()`.
  - Reports `AudioABI::FLAG_SOFTWARE_ONLY` only when no hardware driver is attached.
  - Extended `AudioOpenController` to pass an optional hardware driver while preserving all existing gate and descriptor-lifetime behavior.

- `kernel/syscall.cc`
  - Kept `/dev/audio0` as the single public endpoint.
  - Requires an initialized, usable AC'97 device before a real syscall open and returns `ENODEV` otherwise.
  - Removed the conflicting legacy `/dev/audio` branch and its obsolete `AudioFile(AC97Driver)` constructor call.

### Driver concurrency and failure handling

- `kernel/io/ac97.h` and `kernel/io/ac97.cc`
  - Made initialization, submission, drain, and stop coroutine-aware.
  - Separated lifecycle serialization (`BlockingLock`) from IRQ-visible queue state (`SpinLock`) and documented lock order.
  - Added bounded sleeping waits for descriptor space, queue drain, and halt instead of sleeping while a spinlock is held.
  - Added permanent failure state for FIFO errors/timeouts and made failures visible to writers.
  - Added safe stop/reset sequencing, queue reclamation, completion counts, BAR validation, optional PCI discovery, and DMA-memory lifetime protection.
  - Kept the board-specific Q35 route used by the test configuration: AC'97 at PCI address `0x5`, INTA routed through GSI 21 to vector `0x40`.

- `kernel/machine/machine.S`
  - Clears the x86 direction flag before entering the C++ AC'97 handler, as required by the C++ ABI; `iretq` restores the interrupted flags.

- `kernel/kernel_main.cc`
  - Awaits asynchronous driver initialization.
  - Probes AC'97 before launching userspace; absent or unsupported devices leave `/dev/audio0` unavailable without blocking boot. AC'97 configures only its own IOAPIC route.
  - Drains DMA before shutdown if audio initialized. Drain failures are logged rather than asserted.

- `kernel/memory/physmem.*`, `kernel/memory/vmm.*`, `kernel/io/pci.*`, `kernel/machine/ioapic.*`, and `kernel/structures/idt.cc`
  - Supply the merged driver's DMA-below-4-GiB allocation, physical/virtual mapping support, PCI lookup and BAR access, IOAPIC masking/routing, and AC'97 interrupt vector registration.

### Build and test integration

- `Makefile`
  - Keeps audio off by default for existing QEMU launches.
  - Attaches AC'97 when `QEMU_AUDIO` is set, for example `QEMU_AUDIO=wav,path=ac97-test.wav` or `QEMU_AUDIO=coreaudio` on a host with that backend.

- `tests/audio/playback_state_test.cc`
  - Defines a null `impl::ac97` in the software-only test kernel because that kernel intentionally replaces normal `kernel_main.cc`.

- `tests/audio/hardware/tone.dir/src/main.c`
  - Generates one second of deterministic mono-in-stereo square-wave PCM and writes all bytes to `/dev/audio0`, correctly handling short writes.

- `tests/audio/hardware/validate_wav.py`
  - Opens QEMU's emitted WAV and verifies stereo 16-bit format, at least one second of output, substantial non-silent content, equal channels, and positive/negative amplitude.
  - Uses the WAV container's sample rate for duration because QEMU may resample the 48 kHz guest stream to its 44.1 kHz host voice.

- `tests/audio/hardware/Makefile`
  - Builds the freestanding userspace sample, verifies `STOP` rejects further writes and the device can be reopened, and checks the WAV capture.
  - Boots the normal kernel without AC'97, checks that opening `/dev/audio0` returns `ENODEV`, and requires normal shutdown in both runs.

## Running the tests

Software lifecycle and concurrency tests:

```sh
make -f tests/audio/Makefile -j4 run QEMU_TIMEOUT=45
```

End-to-end AC'97 playback and WAV validation:

```sh
make -C tests/audio/hardware run
```

The hardware test writes its capture to `build/audio-hardware/tone.wav`. That file can be played on the host for an audible check in addition to the automated signal validation.

## Minecraft handoff

See the [OpenAL Soft overlay and guest smoke test](../ports/openal-soft/README.md) for building and packaging the native library, selecting `audio0` through LWJGL, and confirming playback before starting Minecraft. The kernel WAV test does not run OpenAL Soft or Minecraft. A guest C/C++/pthread runtime and a loader for the Minecraft team's target image are still required.

## Current hardware assumptions

The interrupt route is intentionally specific to the test machine configuration in the root `Makefile`: Q35, AC'97 at `pcie.0` address `0x5`, GSI 21, vector `0x40`. Supporting arbitrary physical machines or different virtual PCI placement requires general PCI INTx/ACPI routing discovery rather than changing the playback ABI.
