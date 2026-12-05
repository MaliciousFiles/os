# Audio terms and interface evidence

This note separates source facts from the proposed contract in [audio-plan.md](audio-plan.md). It reports source inspection, not runtime results.

## PCM: samples, frames, channels, and rate

**PCM** means pulse-code modulation. For this plan, PCM data contains numeric signal amplitudes at evenly spaced times, not compressed sound assets. [A]

- A **sample** is one amplitude value for one channel at one time.
- A **channel** is one signal stream. Stereo has left and right channels.
- A **frame** contains one sample from every channel at the same time. Mono has one sample per frame. Stereo has two.
- The **sample rate** gives samples per second **per channel**, equivalently frames per second. At 48 kHz, stereo has 48,000 frames and 96,000 sample values per second. [A] [B]

For the proposed interleaved stereo format, memory holds `L0, R0, L1, R1, ...`. Each pair forms one frame. `S16_LE` means signed 16-bit, little-endian values. Each sample occupies two bytes, so each stereo frame occupies four bytes. [A] [B]

Thus 1,024 frames occupy 4,096 bytes and represent `1024 / 48000 ≈ 21.33 ms`. An audio frame is not a buffer, DMA descriptor, or physical-memory frame.

## Which interface defines each unit?

| Interface | Input | Result or interpretation | Evidence |
|---|---|---|---|
| `write(fd, buf, count)` | File descriptor, buffer pointer, byte count | Returns bytes written, possibly fewer than requested. Libc reports errors as `-1` with `errno` | [W], local wrapper [C1] |
| ALSA `snd_pcm_writei(pcm, buffer, size)` | PCM handle, interleaved data, **frame** count | Returns frames written or a negative error code | [B], `snd_pcm_writei()` |
| QEMU AC97 descriptor | Guest-physical buffer address and length/control word | Low 16 length bits count **16-bit values**, not bytes or stereo frames | [Q], `fetch_bd()`, `write_audio()`, `transfer_audio()` |

These are different interfaces. ALSA documentation explains audio terms. It does not make the proposed device an ALSA implementation.

In QEMU **v10.2.0**, `fetch_bd()` sets `picb = ctl_len & 0xffff`. `write_audio()` converts that count to bytes with `picb << 1`. `transfer_audio()` subtracts transferred bytes with `temp >> 1`. These operations establish the descriptor unit. [Q]

For a 4,096-byte stereo S16_LE buffer, use **2,048** as the descriptor length. That buffer contains **1,024** frames. QEMU's `open_voice()` selects two channels and signed 16-bit little-endian audio. Its reset code selects 48 kHz, but its variable-rate path also accepts rate changes. A fixed 48 kHz guest ABI remains a project choice. [Q]

## What exists locally, and what remains proposed?

The local libc already exposes byte-oriented `write()`. The kernel dispatches it through `buffered_io()` into `OpenFile::write()`. [C1] [C2]

The current `OpenFile` types are `SEEKING`, `CONSOLE`, and `PIPE`. The pathname open path resolves a filesystem node and constructs a `SeekingFile`. Neither path supplies an audio device or audio controls. [C3] [C4]

**The following are proposed project choices, not established Linux/OpenAL requirements or implemented audio code:**

- The `/dev/audio0` name and custom device ABI.
- Fixed 48 kHz, stereo, interleaved S16_LE playback.
- One independent writer.
- Complete-frame alignment for writes, while retaining byte counts.
- A prefill threshold and bounded startup timeout.
- Query/status, stop/reset, and start/rearm controls. [P]

Under this proposal, query returns format, queue, position, and state information. Stop discards pending audio and wakes writers. Start/rearm permits a fresh stream with fresh prefill. The team must still define request numbers, structures, errors, and dispatch. [P]

A successful proposed audio write would mean queue acceptance, not that the speaker has played the data. Standard `write(2)` defines no audio format, prefill, or playback-control protocol. [P] [W]

## OpenAL interfaces and where the functions came from

These interfaces sit at different boundaries. They are not one interchangeable API.

| Boundary | Actual interface | What defines the contract |
|---|---|---|
| Game to OpenAL | `alcOpenDevice`, `alcCreateContext`, `alBufferData`, `alSourcePlay`, source/listener properties | OpenAL's public API and LWJGL bindings [L1] [L2] |
| OpenAL Soft to a playback backend | `BackendBase::open`, `reset`, `start`, `stop`, `getClockLatency` | OpenAL Soft's internal C++ interface [O1] |
| Playback backend to mixer | `DeviceBase::renderSamples` | OpenAL Soft device declaration and existing backend calls [O2] [O3] |
| Custom backend to this kernel | Byte writes plus proposed device controls | The team's new audio ABI. Standard `write()` supplies only the generic byte-transfer contract [P] [W] |
| Kernel to virtual AC97 | I/O registers, descriptors, and device status | The selected Intel controller interface and QEMU's implementation [Q] |

The OpenAL Soft links below use commit `7f9c6de1162b1d4604b9a2f8bcd6c53021566221`, recorded by the native artifact in the main investigation. The internal backend interface can change across revisions. Match the source revision rather than assuming a stable plugin ABI.

### The real backend method set

`BackendBase` declares these playback lifecycle and timing methods. Capture methods exist separately. [O1]

```cpp
virtual void open(std::string_view name) = 0;
virtual auto reset() -> bool;
virtual void start() = 0;
virtual void stop() = 0;
virtual auto getClockLatency() -> ClockLatency;
```

The base stores a `DeviceBase` pointer as `mDevice`. That object supplies output settings and access to the mixer. The backend does not receive Minecraft sound events through a `transfer()` method. [O1] [O2]

There is no required playback `transfer()` method in this interface. “Transfer” in the earlier explanation named a responsibility, not an upstream function. A custom backend can use a helper with that name, but OpenAL Soft does not require one.

### Start versus repeated transfer

In the OSS backend, `start()` clears the stop flag and creates a thread that runs `mixerProc()`. The method does not contain the continuing block-transfer loop. See lines 437–446. [O3]

The worker waits for output readiness, calls `renderSamples()`, and writes the resulting buffer. It keeps the unwritten suffix after a partial write. It repeats while the device remains connected and no stop request exists. See lines 291–337. [O3]

The render call divides the byte-buffer size by `frameSizeFromFmt()` before requesting output. `frameSizeFromFmt()` multiplies sample width by channel count. These operations establish that this render count denotes frames, despite the declaration's `numSamples` name. [O2] [O3]

The mixer fills caller-supplied storage. Thus its output includes changed buffer contents, not merely a C++ return value. A backend's `start()` also produces a state change and a running worker despite its `void` return type.

A useful conceptual lifecycle is:

```text
open -> configure -> start
                       |
                       +-> worker repeats:
                             wait for capacity
                             render a block
                             submit all bytes
                       |
                     stop -> terminate and join the worker
```

The proposed custom backend must also make blocked transfers cancellable. Do not copy the OSS stop sequence blindly onto a different blocking-device contract. [P]

`alSourcePlay()` starts an individual OpenAL source. `BackendBase::start()` starts the device's output mechanism. They are different operations at different layers. Multiple sources can share one active output backend. [L1] [O1] [O3]

### How to verify inputs and outputs from source

1. Read the declaration to identify parameters and return values.
2. Read callers to identify actual argument values and units.
3. Read an implementation to find buffer writes, state changes, and other effects.
4. Check the receiving interface's count units and error rules.
5. Label new project policies as proposals rather than upstream requirements.

For this design, the evidence gives a mixer-to-buffer step and an existing buffer-to-device-write pattern. The custom kernel interface joins those steps to our driver. Its pathname, controls, format restrictions, and queue policy still need a written contract.

## Sources

- [A] [ALSA PCM guide](https://www.alsa-project.org/alsa-doc/alsa-lib/pcm.html): opening definitions, “Read / Write transfer,” and “Hardware related parameters.”
- [B] [ALSA PCM API](https://www.alsa-project.org/alsa-doc/alsa-lib/group___p_c_m.html): `snd_pcm_format_t`, `snd_pcm_set_params()`, and `snd_pcm_writei()`.
- [W] [Linux man-pages `write(2)`](https://man7.org/linux/man-pages/man2/write.2.html): description and return value.
- [Q] [QEMU v10.2.0 `hw/audio/ac97.c`](https://github.com/qemu/qemu/blob/v10.2.0/hw/audio/ac97.c): functions named above, `mixer_reset()`, and `nam_writew()`.
- [C1] [`user/libc/syscall.c:37–55`](user/libc/syscall.c#L37-L55): error conversion and `write()` wrapper.
- [C2] [`kernel/syscall.cc:181–199, 286–304`](kernel/syscall.cc#L181-L199): byte-buffer helper and write dispatch.
- [C3] [`kernel/structures/pcb.h:38–56`](kernel/structures/pcb.h#L38-L56): file types and virtual I/O interface.
- [C4] [`kernel/syscall.cc:516–565`](kernel/syscall.cc#L516-L565): pathname open path.
- [P] [Audio plan §16](audio-plan.md#16-proposed-kernel-playback-contract): proposed endpoint, controls, and queue behavior.
- [L1] [LWJGL `AL10` API documentation](https://javadoc.lwjgl.org/org/lwjgl/openal/AL10.html): `alBufferData`, `alSourcePlay`, and source/listener functions. The page is mutable.
- [L2] [LWJGL `ALC10` API documentation](https://javadoc.lwjgl.org/org/lwjgl/openal/ALC10.html): device and context functions. The page is mutable.
- [O1] [Pinned OpenAL Soft `alc/backends/base.h`](https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/base.h): `BackendBase` and `BackendFactory`.
- [O2] [Pinned OpenAL Soft `core/device.h`](https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/core/device.h#L330-L406): frame-size conversion and mixer declarations.
- [O3] [Pinned OpenAL Soft `alc/backends/oss.cpp`](https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/oss.cpp): worker at lines 291–337, startup at 437–446, and stop at 449–456.
