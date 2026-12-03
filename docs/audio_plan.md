# Minecraft Java audio: architecture, research, and implementation plan

Research date: 2026-11-21.

## Recommended scope and reading order

Build a playback-only PCM device in the kernel. Connect OpenAL Soft to that device through a small custom backend. Keep sound decoding, mixing, resampling, and positional audio in user space.

For the current repository, start with QEMU's Intel 82801AA AC97 controller. Prefer virtio-sound instead if another group first supplies a working shared virtio transport. These are recommendations, not existing project decisions or tested implementations.

The first useful result is a generated stereo tone from a static guest program. Do not wait for Minecraft, Java, or graphics before testing the kernel audio path.

Read these sections first:

- Section 3 establishes the actual client audio path.
- Section 12 compares architecture choices.
- Section 13 maps the work to this repository.
- Sections 14–17 cover QEMU, hardware, the playback contract, and timing.
- Section 18 defines milestones and acceptance tests.
- Section 19 lists risks, team dependencies, and scope limits.
- Section 11 and the final source index link the primary evidence.

Sections 1–11 preserve the detailed user-space investigation. Later sections add kernel findings and a proposed complete design. No driver or runtime code changed during this research.

## 1. Scope, constraints, and evidence labels

The project runs Linux x86-64 binaries on a custom kernel with a partial Linux ABI. The project plans to reuse a Linux HotSpot runtime and its matching user-space libraries.

The original context describes an Apple Silicon Mac. The user later confirmed Linux development, including UTCS lab machines if necessary. Use an x86-64 Linux machine as the preferred development baseline. Check its architecture, KVM permissions, emulator build, and lab policy before relying on acceleration.

`context.md` does not describe an audio interface. It reports incomplete clocks, thread support, readiness, and dynamic-loading support. Sections 13–17 check the relevant kernel source and QEMU interfaces. The context is a starting point, not a replacement for current source inspection.

This note uses three evidence labels:

- **Verified:** official metadata, downloaded artifact bytes, or upstream source supports the statement.
- **Inference:** the evidence supports a design conclusion, but no guest execution confirms it.
- **Proposal:** a choice for the parent plan to test. It is not an existing project feature.

Static artifact inspection does not prove runtime behavior. No Minecraft client, Java audio probe, OpenAL build, or guest playback test ran during this research.

## 2. Version findings and reproducible inputs

### 2.1 Minecraft 26.3 and LWJGL 3.4.3 are verified

The official version manifest reported release `26.3` and snapshot `26.4-snapshot-10` during this research. The release claim is an observation on the research date. It is not a permanent meaning of “latest.” [M1]

Mojang's 26.3 release notes date the release to September 15, 2026. They describe SDL3 as the new window-management, input, and platform-integration backend. They do not establish SDL3 as the game's audio API. [M4]

Both inspected 26.3 metadata documents name these dependencies:

| Dependency | Version or value | Evidence |
|---|---|---|
| Java runtime major version | `25` | `javaVersion.majorVersion` |
| LWJGL core | `org.lwjgl:lwjgl:3.4.3` | Library entry |
| LWJGL OpenAL bindings | `org.lwjgl:lwjgl-openal:3.4.3` | Library entry |
| Linux OpenAL native artifact | `org.lwjgl:lwjgl-openal:3.4.3:natives-linux` | Linux library rule |
| LWJGL SDL bindings | `org.lwjgl:lwjgl-sdl:3.4.3` | Library entry |
| LWJGL STB bindings | `org.lwjgl:lwjgl-stb:3.4.3` | Library entry |
| JOrbis | `org.jcraft:jorbis:0.0.17` | Library entry |

These are verified metadata facts. Dependency presence alone does not prove which API a game subsystem uses. [M2] [M3]

The upstream LWJGL repository also has release `3.4.3`. Its annotated tag resolves to commit `30fac9b95f99cda97312232be25ba55297bf9951`. The source links below use that commit. [L1]

### 2.2 The context metadata is valid, but it is not the manifest's current document

The URL in `context.md` still returned valid 26.3 metadata. Its content SHA-1 matched its package identifier. The manifest now points to another content-addressed document. [M1] [M2] [M3]

| Input | SHA-1 or commit | Inspection result |
|---|---|---|
| Metadata from `context.md` | `9f67e10ed013deeaad20ac3c800652765d493408` | Retrieved and hash checked |
| Metadata selected by the current manifest | `ead839cbccf0ddf013c3f935f2840080b5cb0d26` | Retrieved and hash checked |
| 26.3 client JAR | `e877b6a07acd633fb3bb475002175cec036e7b87` | Retrieved and hash checked. Size: 41,483,720 bytes |
| OpenAL Linux native JAR | `7daa62f9f7b38b30e8a3d3bc7069e9b2e3cd52f0` | Retrieved and hash checked. Size: 1,159,799 bytes |
| OpenAL shared object inside that JAR | `b73b298f9587a1845927957caf05885fa29450c0` | Hash matched the JAR's `.sha1` record. Size: 2,494,376 bytes |
| Asset index from current metadata | `f3df28b441565ca4e5deb9cda856d90df62e1433` | Retrieved and hash checked |

The two metadata documents differ in `arguments` and `assetIndex`. Their client download and library lists match. The changed JVM argument concerns the `x86` architecture rule. The current asset index also has different content. [M2] [M3] [M5] [M6] [M7]

**Proposal:** pin the metadata document, client, libraries, and asset index together. Do not record only the game version. Mojang can update metadata without changing the client JAR.

SHA-1 checks establish consistency with the inspected metadata. They do not constitute an independent publisher-signature check or a reproducible-build check.

### 2.3 The bundled OpenAL Soft build has an exact source revision

The native JAR contains `linux/x64/org/lwjgl/openal/libopenal.so`. Its metadata records these files:

- `META-INF/linux/x64/org/lwjgl/openal/libopenal.so.git`
- `META-INF/linux/x64/org/lwjgl/openal/libopenal.so.sha1`

The `.git` file names OpenAL Soft commit `7f9c6de1162b1d4604b9a2f8bcd6c53021566221`. The shared object contains the version string `1.1 ALSOFT 1.25.2`. [M7]

GitHub resolves that commit in the upstream OpenAL Soft repository. The comparison reports eleven commits after tag `1.25.2`. Therefore, “OpenAL Soft 1.25.2” alone does not identify the bundled source state. [O1] [O2]

The `.git` record is publisher-supplied provenance. This research did not reproduce the binary or establish its complete build configuration.

**Proposal:** start a port from that exact revision. Treat another OpenAL Soft release as a separate compatibility choice. The current release page is useful context, not a substitute for the bundled revision. [O3]

## 3. The verified audio chain

### 3.1 Chain for the inspected 26.3 client

The inspected path is:

1. Minecraft selects sound resources.
2. Java/JOrbis decodes Ogg audio into sample buffers.
3. LWJGL forwards OpenAL calls to OpenAL Soft.
4. OpenAL Soft processes sources and produces mixed output frames.
5. The selected backend submits those frames to a playback endpoint.

A custom playback endpoint would replace the last platform-specific part. It would not replace Minecraft's sound engine or OpenAL's source model.

The evidence comes from the official, hash-checked client JAR. Inspection covered class constant pools and selected bytecode call sites. The class files use major version `69`, consistent with Java 25. This was static inspection, not a game trace. [M5]

| Artifact location | Observed calls or checks | What the evidence establishes |
|---|---|---|
| `net.minecraft.client.sounds.SoundEngine` | Creates `com.mojang.blaze3d.audio.Library`. Uses complete buffers and streams | Minecraft connects its sound engine to the OpenAL wrapper |
| `com.mojang.blaze3d.audio.Library.init` | Calls `ALC.createCapabilities`, `alcCreateContext`, `alcMakeContextCurrent`, and `AL.createCapabilities` | The playback initialization path uses LWJGL OpenAL |
| `Library.tryOpenDevice` | References `ALC10.alcOpenDevice` | The game opens an ordinary playback device |
| `com.mojang.blaze3d.audio.Channel` | References source creation, playback, pause, position, gain, pitch, and buffer queues | OpenAL manages playback sources and streams |
| `com.mojang.blaze3d.audio.Listener` | References `alListener3f` and `alListenerfv` | The game supplies listener position and orientation |
| `com.mojang.blaze3d.audio.SoundBuffer` | References `AL10.alBufferData` | The game sends decoded buffers to OpenAL |
| `SoundBufferLibrary.lambda$getCompleteBuffer$1` | Constructs `JOrbisAudioStream`, reads all samples, and creates a `SoundBuffer` | The inspected complete-buffer path uses JOrbis |
| `SoundBufferLibrary.lambda$getStream$0` | Constructs `JOrbisAudioStream` on the non-looping path | The inspected streaming path also uses JOrbis |
| `net.minecraft.client.sounds.JOrbisAudioStream` | References JCraft Jogg classes and JOrbis synthesis functions | Ogg container parsing and Vorbis decoding occur before OpenAL playback |
| `com.mojang.blaze3d.audio.CallbackDeviceTracker` | Checks `ALC_SOFT_system_events` | Device-event support is a separate capability |
| `Library.createDeviceTracker` | References callback and polling trackers | The artifact contains a polling alternative |

These locations identify the exact artifact evidence. They are not claims about every historical or future Minecraft version. [M5]

### 3.2 SDL3 windowing does not imply SDL audio

The release notes identify SDL3's windowing and input role. The client call sites independently establish OpenAL playback. A custom SDL3 video driver alone will not connect this audio path to a kernel playback endpoint. [M4] [M5]

OpenAL Soft itself has an optional SDL3 output backend. At the pinned revision, CMake disables both SDL2 and SDL3 backends by default. The SDL3 backend explicitly initializes `SDL_INIT_AUDIO` and submits mixed audio with `SDL_PutAudioStreamData`. [O4] [O10]

Two distinct designs are therefore possible:

1. Add an OpenAL Soft backend that uses the project's playback endpoint directly.
2. Enable OpenAL Soft's SDL3 backend and also supply a working SDL3 audio driver.

**Inference:** the first design is the narrower audio-only port. The second design can make sense if the project already plans an SDL3 audio driver. Neither follows automatically from SDL3 windowing.

### 3.3 Do not assume STB decodes this version's game audio

The metadata includes STB, but the inspected sound-buffer paths construct `JOrbisAudioStream`. Its synthesis calls include `synthesis_headerin`, `synthesis_init`, `synthesis_blockin`, and `synthesis_pcmout`. [M3] [M5]

`JOrbisAudioStream` constructs an `AudioFormat` with a 16-bit sample size. `OpenAlUtil.audioFormatToOpenAl` handles standard mono and stereo 8-bit and 16-bit PCM formats. `SoundBuffer` then supplies the buffer through `alBufferData`. [M5]

The use of `javax.sound.sampled.AudioFormat` does not establish Java Sound playback. The inspected output path uses OpenAL, not a Java Sound playback line.

The current asset index lists `.ogg` sound objects and `minecraft/sounds.json`. For example, it lists `minecraft/sounds/ambient/cave/cave1.ogg`. This confirms required sound resources outside the client JAR. This research did not download or classify every sound asset. [M6]

**Version caveat:** another Minecraft version can use another decoder. This note does not establish the decoder or loader behavior for the 1.12.2 fallback. Do not transfer LWJGL 3 properties or these class names to LWJGL 2 without another inspection.

## 4. Software processing stays in user space

OpenAL Soft describes itself as a software implementation of OpenAL 3D audio. Its documented features include distance attenuation, Doppler shift, directional emitters, streaming, and optional effects. [O3]

The pinned mixer confirms the division of work. `DeviceBase::renderSamples` processes sources and effects, applies output processing, and converts samples into the final output buffer. The output conversion can interleave channels and change the sample type. [O11]

| Work | Location in this path | Kernel requirement implied by this work |
|---|---|---|
| Sound-event selection, resource lookup, category settings | Minecraft Java code | Ordinary application support |
| Ogg container parsing and Vorbis decoding | Minecraft's JOrbis path | No kernel Ogg decoder |
| Source and listener state | Minecraft through OpenAL calls | No kernel 3D-source API |
| Distance processing, pitch/resampling, mixing, and optional spatial filters | OpenAL Soft | CPU time and working user-space runtime support |
| Final output format and channel order | OpenAL Soft plus its backend | One agreed PCM playback contract |
| Physical or virtual playback transport | Parent plan | Outside this note |

The backend needs final PCM frames. It does not need Ogg files, Minecraft sound identifiers, source positions, or per-source volume controls. The parent plan need not add those concepts to the kernel interface. This is a design inference from the verified mixer boundary. [O5] [O7] [O11]

OpenAL Soft mixes with 32-bit floating-point samples internally. It can convert to integer output. The source configuration documents sample types, output channels, frequency, resamplers, and stereo encoding. [O12]

HRTF also runs in software. The pinned configuration describes full per-source HRTF and cheaper ambisonic HRTF modes. Full HRTF can cost more CPU time. Basic stereo panning is a valid initial test mode. [O12]

Do not equate stereo output with the absence of positional audio. OpenAL Soft can spatialize sources into a stereo mix. Do not equate HRTF support with a need for special audio hardware. [O3] [O12]

The inspected game checks `ALC_SOFT_HRTF` before its HRTF context-attribute path. This does not establish a default user setting. It also does not prove that every positional feature requires HRTF. [M5]

## 5. OpenAL Soft backend choices

### 5.1 Existing backends and their dependency costs

The pinned registry includes platform backends under build-time conditions. It also includes null output and an optional file writer. A source-tree backend is not proof that the shipped binary enables it. [O4] [O6]

| Backend or family | Interface it targets | Meaning for this project |
|---|---|---|
| PipeWire | PipeWire client API and its runtime services | Adds a user-space service stack and its ABI needs |
| PulseAudio, selected as `pulse` | PulseAudio client API and server | Does not work merely because a PCM device exists |
| ALSA | `libasound` and ALSA interfaces | Requires an ALSA-compatible path below the client library |
| OSS, selected as `oss` | Device files and OSS control requests | Smaller than a sound server, but still a specific ABI |
| JACK | JACK client API and server | Adds another service dependency |
| PortAudio, selected as `port` | PortAudio | Delegates the platform port to another library |
| SDL2 or SDL3 | SDL audio | Requires a working SDL audio driver |
| `null` | Software clock and a mixer thread | Advances playback without audible output |
| `wave` | An output file | Captures the mix for inspection, not live playback |
| Loopback extension | Application-provided output buffer | Lets a caller render audio manually |

The registry also contains Windows, Apple, Android, Solaris, and BSD-oriented choices. Those interfaces do not become Linux guest audio interfaces because the host uses macOS. [O6]

The OSS source is a useful comparison. Its playback path opens a device, configures it with OSS control requests, mixes samples, and writes them. It handles partial writes and temporary errors. Creating a file named `/dev/dsp` does not implement that behavior. [O9]

**Proposal:** avoid ALSA, PulseAudio, and PipeWire emulation solely for this audio milestone. Compare a custom OpenAL Soft backend against an explicitly scoped OSS-compatible interface. The parent plan must estimate the latter's complete contract.

### 5.2 Backend selection must be explicit during bring-up

`ALSOFT_DRIVERS` overrides the `drivers` configuration setting. A list without a trailing comma excludes unlisted backends. A trailing comma permits additional backends. The source documents `oss` and `oss,` as different choices. [O12] [O13]

Select diagnostic backends explicitly for tests. The default-selection comment says it excludes null output and the file writer. However, the range boundary appears to retain the null entry. [O6]

**Static inference:** null could become the playback factory if no earlier factory initializes and reports playback support. This does not establish fallback after device-open, reset, or playback failure. The shipped object's behavior remains untested. Check logs instead of assuming either a hard failure or audible output.

Use the following settings as diagnostic controls, not proof of a successful guest port:

- `ALSOFT_DRIVERS=null` selects null output.
- `ALSOFT_DRIVERS=wave` selects the file writer when the build includes it.
- `ALSOFT_LOGLEVEL=3` enables informational logs, warnings, and errors.
- `ALSOFT_LOGFILE` selects a log file and clears its previous contents at initialization.
- `ALSOFT_CONF` selects an additional configuration file.

The file writer also needs its `[wave]` `file` setting. An empty filename prevents opening the backend. The writer overwrites the selected file. The test environment must provide a disposable, writable destination. [O12] [O13]

Do not use “the game runs with null audio” as evidence of audible playback. Do not let backend fallback hide a failed custom-backend selection.

### 5.3 Loopback is a test tool, not a configuration-only replacement

`ALC_SOFT_loopback` creates a special device with `alcLoopbackOpenDeviceSOFT`. The caller supplies the output format and calls `alcRenderSamplesSOFT` to advance audio. A loopback device does not advance with wall-clock time by itself. [O14]

The inspected Minecraft path calls ordinary `alcOpenDevice`. Therefore, loopback alone does not redirect an unmodified game. A wrapper would need device interception, render scheduling, and careful context handling. That exceeds a simple configuration change. [M5] [O14]

**Proposal:** use loopback for isolated format and spatialization tests. Use a normal playback backend for the unchanged game.

## 6. Minimal custom playback backend

This section describes a proposed port boundary. It does not define a finished kernel ABI or provide implementation code.

### 6.1 Upstream interfaces to preserve

At the pinned revision, `BackendBase` exposes these playback lifecycle methods:

- `open(std::string_view name)`
- `reset()`
- `start()`
- `stop()`
- `getClockLatency()`

`BackendFactory` supplies initialization, capability checks, enumeration, backend creation, and optional event support. The interface distinguishes `Playback` from `Capture`. A backend can report playback support without capture support. [O5]

The default `BackendBase::reset` throws an error. A playback port must provide a real reset path. The default latency method estimates queue latency from the device's buffer settings. A port can override that estimate if its endpoint exposes better information. [O8]

The null backend provides a small lifecycle reference. It owns a thread, uses a steady clock, renders elapsed frames, and joins the thread at stop. It discards the output. It is not itself a playback-device implementation. [O7]

The OSS backend provides a push-output reference. It calls `renderSamples` with an output buffer and then writes the resulting bytes. Its format and control operations remain OSS-specific. [O9]

A new backend needs build integration and a registry entry. `ALSOFT_DRIVERS` selects registered backend names. It is not an arbitrary shared-object plugin loader. These internal C++ interfaces are a source-level integration point, not a stable external plugin ABI. [O4] [O5] [O6]

“Transfer” describes repeated work inside the backend's playback loop. It is not a required playback method in `BackendBase`. In the OSS reference, `start()` launches `mixerProc()`. That worker calls `renderSamples()` and writes each rendered block. See [audio-interfaces.md](audio-interfaces.md) for the interface evidence and PCM units.

### 6.2 Proposed first playback contract

Start with one output device and one fixed format. A reasonable test candidate is interleaved stereo, signed 16-bit little-endian PCM at 48,000 frames per second. This is a proposal, not a hardware finding.

That candidate uses four bytes per frame and 192,000 bytes per second. Confirm the endpoint format before selecting it. The backend must set the OpenAL device format to the actual endpoint format. A configuration hint alone is insufficient. [O9] [O12]

The first contract should state:

1. The channel order and sample encoding.
2. The output frame rate.
3. The unit for every count, offset, and capacity.
4. The queue capacity and full-queue behavior.
5. The meaning of partial writes and interrupted operations.
6. The underrun policy.
7. The behavior when playback stops or the device fails.
8. The mechanism that releases a blocked writer during shutdown.
9. The definition and precision of playback position or queued-frame queries.

Do not confuse a sample with a frame. A stereo frame contains one sample for each channel.

A fixed-format endpoint can avoid initial format-negotiation control requests. It does not remove the need for correct lifecycle, pacing, and errors. The endpoint name and exact operations remain decisions for the parent plan.

### 6.3 Proposed backend behavior

During open and reset, validate the selected device and establish the actual format. Set the OpenAL output format, channel order, update size, and buffer size consistently. [O5] [O9]

During playback, render bounded blocks into a reusable buffer. Submit all rendered bytes before reusing that buffer. Handle partial progress and temporary failures without dropping an arbitrary part of a frame. The OSS source illustrates this pattern. [O9]

Prefer endpoint backpressure or a bounded readiness wait for pacing. If the endpoint cannot provide either, use a verified monotonic clock and bounded waits. Do not tie playback progress to Minecraft render frames or game ticks.

Keep allocation, file discovery, resource decoding, and logging outside the steady playback loop when practical. A backend should not busy-wait when its queue is full. A stop request must terminate and join its worker.

Report a permanent endpoint failure as a device failure. Do not silently discard output while claiming successful playback. Initially, advertise no capture and no unsupported device-event capabilities.

Keep latency estimates consistent with queued audio. The default backend estimate can support a first test. It cannot prove physical playback position or accurate latency. [O8]

**Inference:** this approach can preserve vanilla Java classes and LWJGL bindings. Only the OpenAL Soft library and the lower playback endpoint need platform-specific changes. Actual compatibility remains an integration test.

## 7. Rebuild and library-replacement concerns

### 7.1 Replace OpenAL Soft at its C API boundary

LWJGL's `ALC` class loads an OpenAL shared library and resolves OpenAL function addresses. `SharedLibraryAL` uses `alcGetProcAddress`. The module is not a replacement for the game's whole LWJGL runtime. [L2]

**Proposal:** keep the matching LWJGL 3.4.3 Java modules and core native support. Replace only OpenAL Soft first. A backend change does not inherently require a new Java binding or a modified client JAR.

Preserve exported OpenAL and ALC C functions, their calling conventions, type sizes, opaque handles, and ownership rules. Preserve function lookup through `alGetProcAddress` and `alcGetProcAddress`. Do not expose internal backend C++ types to LWJGL. [L2] [O5] [O6]

Matching “OpenAL 1.1” is necessary but not sufficient for this client. `Library.init` checks these capabilities and has failure paths when they are absent:

- OpenAL C interface version 1.1, represented by `OpenALC11`.
- `AL_EXT_source_distance_model`.
- `AL_EXT_LINEAR_DISTANCE`.

The game also checks optional HRTF, disconnect, and device-event features. Preserve truthful extension reporting and the functions behind every advertised extension. The artifact contains a device-tracker polling path. [M5]

Do not substitute a tiny OpenAL stub that only accepts PCM buffers. Minecraft also needs source state, queues, listener state, source counts, and extension semantics. Reuse OpenAL Soft's existing implementation instead. [M5] [O11]

### 7.2 LWJGL provides an explicit library-name override

The pinned configuration defines `org.lwjgl.openal.libname`. `ALC.create` uses that value when it chooses the library to load. `Library.loadNative` handles an absolute path before classpath extraction and directory searches. [L2] [L3] [L4]

**Proposal:** set `org.lwjgl.openal.libname` to the absolute guest path of the rebuilt library before `ALC` initializes. This is the clearest source-supported override. The exact guest path is not yet defined.

`org.lwjgl.librarypath` is another supported search mechanism. The source also handles bundled-resource extraction and `java.library.path`. Those paths interact with packaged resources and loader state. Do not assume a filename copied beside the game wins every search. [L3] [L4]

The official launch metadata sets `java.library.path` and `org.lwjgl.system.SharedLibraryExtractPath` separately. It also includes `--enable-native-access=ALL-UNNAMED`. Preserve the applicable official launch arguments while testing an audio override. [M3]

The inspected JAR names its file `libopenal.so`, while the ELF `SONAME` is `libopenal.so.1`. Record both names when packaging. An absolute-path override can avoid ambiguity, but dependency resolution still has to work. [M7]

Loader debug logs and the process's loaded-library mappings should confirm the actual object. A successful load of some OpenAL library does not prove replacement success.

**Unverified:** this research did not launch Minecraft with the override. The upstream loader supports it, but the complete direct-launch environment remains a test.

### 7.3 Build for the guest, not the macOS host

The pinned OpenAL Soft source requires C++20 and CMake 3.13 or newer. It also uses C and thread support. Its CMake project includes bundled formatting support. An older release's compiler requirements may differ. [O4]

Build a Linux x86-64 ELF shared object against the intended guest sysroot. A native Apple Silicon build would produce the wrong architecture and operating-system format. A matching full x86-64 Linux environment offers a clear baseline.

For a minimal port, disable unused platform backends and optional tools deliberately. Relevant controls include `ALSOFT_BACKEND_*`, `ALSOFT_EXAMPLES`, `ALSOFT_UTILS`, and `ALSOFT_RTKIT`. Keep the custom backend and chosen diagnostic backends. Inspect the resulting configuration and ELF dependencies. [O4]

OpenAL Soft can load optional backend libraries with `dlopen`. Therefore, `DT_NEEDED` alone does not list every possible runtime dependency. The pinned build exposes `ALSOFT_DLOPEN` for this mechanism. [O4]

Real-time scheduling is not an initial requirement. The configuration states that `rt-prio` values of zero or less disable priority requests. The Linux helper can otherwise attempt pthread scheduling and RTKit. A minimal port can disable RTKit and test ordinary scheduling first. [O12] [O16]

Do not assume this removes all timing requirements. Even null output uses a thread, a steady clock, and sleeps. [O7]

### 7.4 Measured dependencies of Mojang's OpenAL native artifact

The downloaded object is ELF64, little-endian, x86-64, and a shared object. Its direct `DT_NEEDED` entries are:

- `libdl.so.2`
- `libstdc++.so.6`
- `libm.so.6`
- `libgcc_s.so.1`
- `libpthread.so.0`
- `libc.so.6`
- `ld-linux-x86-64.so.2`

A byte-string scan found `GLIBC_2.28`, `GLIBCXX_3.4.22`, and `CXXABI_1.3.11`. This inspection did not map version requirements to undefined dynamic symbols. The source artifact is the native JAR in the version metadata. [M7]

These strings alone do not establish minimum runtime versions for this object or the complete client. A rebuild can produce different requirements. Inspect ELF version-need records and dynamic symbols before declaring runtime minimums.

**Proposal:** retain one coherent guest loader, libc, C++ runtime, and compiler-support set. Do not mix an arbitrary rebuilt library with unrelated runtime files. Check symbol versions, indirect dependencies, TLS, and thread behavior on Linux before guest testing.

### 7.5 Licensing and redistribution

The pinned OpenAL Soft `COPYING` file contains the GNU Library General Public License, version 2. Representative backend source headers permit version 2 or a later version. Do not label the complete port “LGPL 2.1 only” without checking the exact files and chosen license terms. [O7] [O15]

If the project distributes a modified OpenAL Soft library, retain the required notices and document changes. Provide corresponding source under the applicable terms. Include the build material needed to reproduce the library. Review sections 1, 2, 4, and 6 for the actual distribution arrangement. [O15]

A shared-library replacement is technically convenient and preserves a replaceable boundary. It is not, by itself, a complete license-compliance procedure. The selected license version and distribution method still matter.

The LGPL text distinguishes a work that uses the library from a modified library. It also distinguishes aggregation on a distribution medium. A syscall connection does not automatically impose the library license on independently written kernel code. Keep the components and distribution terms separate. [O15]

LWJGL's own license uses BSD-style redistribution conditions. Those terms do not replace OpenAL Soft's license. OpenAL Soft also carries separate third-party notices for components such as PFFFT, GSL, and fmt. Preserve the applicable notices for the selected build. [L5] [O17P] [O17G] [O17F]

Do not infer rights to redistribute Minecraft, its assets, or a runtime from a native library license. Distribute project-owned port changes separately when possible. Review the applicable Minecraft EULA and runtime terms before publishing an image. The EULA request timed out during this research, so this note does not assess its current text.

This section identifies engineering compliance tasks. It is not legal advice.

## 8. Dependencies to budget and measure

| Dependency | Status | Action for the larger plan |
|---|---|---|
| Official sound assets and `sounds.json` | Verified in the asset index | Include the pinned resource set and its lookup paths |
| JOrbis 0.0.17 | Verified in metadata and client call sites | Keep the Java dependency. Do not add a kernel Vorbis decoder |
| Matching LWJGL core and OpenAL Java modules | Verified loader and call path | Preserve versions while replacing only OpenAL Soft |
| Linux ELF loader, libc, C++ runtime, and compiler support | Verified direct dependencies of the shipped OpenAL object | Validate the complete guest runtime set |
| Threads, synchronization, TLS, clocks, and waits | Supported by source and binary evidence | Trace actual behavior on the selected libc and build |
| Backend-specific services | Conditional on the build and selected backend | Remove unused dependencies instead of recreating whole service stacks |
| Writable extraction, configuration, log, and test-output paths | Verified loader and diagnostic behavior | Provide only the paths used by the chosen launch and tests |
| HRTF data | Conditional on the selected mode and build | The build can embed data or install data files |
| libsndfile | Used by several upstream examples | Do not mistake an example dependency for a vanilla playback dependency |
| SDL3 | Optional OpenAL backend or example dependency | Do not add it to the audio path without an explicit design choice |

The build exposes `ALSOFT_EMBED_HRTF_DATA`. `alplay` and `alstream` depend on libsndfile in the pinned CMake source. The pinned `alloopback` example uses SDL3 for its output. The loopback extension itself does not require that example's SDL3 transport. [O4] [O14] [O18L]

This note does not provide a measured audio syscall list. Thread, sleep, loader, and file operations can vary with the toolchain and libc. Backend libraries can add sockets, control requests, and readiness operations.

**Proposal:** trace the exact rebuilt object and its probes in the existing native x86-64 Linux measurement environment. Do not use Rosetta-derived syscall results. Compare those traces with guest failures, as `context.md` requires.

The current kernel's resource limits and missing ABI features can prevent library initialization before audio transport starts. Treat a loader failure separately from a playback-endpoint failure.

## 9. Proposed tests and acceptance evidence

The following tests remain unrun. They form a user-space test ladder, not a report of working audio.

| Stage | Test | Acceptance evidence |
|---|---|---|
| 1. Provenance | Inspect the selected metadata, JARs, shared object, and build revision | Recorded URLs, hashes, platform, source revision, build options, and dependencies |
| 2. Library load | Load the replacement in a small Linux OpenAL probe | Loader logs identify the intended object. Required symbols resolve |
| 3. Capabilities | Create a device and context. Query versions and extensions | OpenAL 1.1 and the client's required extensions pass |
| 4. Null output | Play a generated PCM source through explicit null output | Source state advances. Queue processing and shutdown work. No audible claim |
| 5. File output | Send the same source through the file writer | Correct duration, frame rate, channels, and nonzero sample data |
| 6. Loopback | Render a known frame count into caller memory | Frame accounting and sample bounds pass without a real-time output device |
| 7. Backend alone | Test the custom backend against a controlled test sink | Partial writes, backpressure, stop, and permanent failures behave correctly |
| 8. Guest library | Repeat load, capability, null, and file tests on the custom kernel | Guest logs isolate ABI failures before device transport |
| 9. Guest playback | Play known PCM through the custom backend and parent endpoint | Correct speed, channel order, bounded buffering, and clean stop |
| 10. LWJGL | Repeat with the matching Java/LWJGL modules and the explicit override | The Java path loads the replacement and preserves source semantics |
| 11. Decode path | Use the game's JOrbis classes with a pinned Ogg resource | Decoded frame count and format agree with a Linux baseline |
| 12. Minecraft | Test UI sounds, a short effect, positional sounds, and streamed music | Logs identify the custom device. Audible output and stream continuity pass |

Use a generated PCM signal before a compressed sound asset. This separates playback from resource loading and decoding. Use distinct left and right signals to test channel order.

Test simultaneous sources and listener movement. Test a stereo stream separately from positional effects. Test pause, resume, sound reload, and shutdown. Add HRTF only after basic stereo output works.

Use a long stream to expose pacing drift and queue leaks. Record underruns, queued frames, and observed latency. Do not accept a growing queue as a fix for an output-rate mismatch.

For error tests, force a full queue, a partial transfer, an interrupted wait, and endpoint failure. Confirm that stop releases blocked work. Confirm that device polling does not fail when event callbacks are unsupported.

QEMU TCG can cause scheduling delays. A larger bounded buffer can trade latency for underrun tolerance. It cannot establish adequate CPU capacity for Minecraft, software graphics, decoding, and spatialization together.

`openal-info` is an upstream capability probe. The repository also supplies playback and streaming examples. Inspect their dependencies before copying them into the guest. The SDL3-based loopback example is not a dependency-free port test. [O4] [O18I] [O18P] [O18S] [O18L]

## 10. Open questions and research limits

### 10.1 Questions to resolve through implementation

1. Does the proposed 48 kHz stereo S16_LE endpoint pass the hardware and library tests in sections 15–18?
2. Does the proposed blocking-write transport meet the measured scheduling budget?
3. Does the explicit stop operation release blocked transfers under every tested failure?
4. How accurately do queue queries describe device consumption rather than host speaker presentation?
5. Which exact loader, libc, C++ runtime, and sysroot will the OpenAL rebuild target?
6. Will the team pin the bundled OpenAL revision or deliberately select another version?
7. Does the complete direct-launch environment honor the OpenAL absolute-path override as the upstream loader predicts?
8. Which backends does the shipped object enable? What does it select when no real playback service or device works?
9. Which audio-related syscalls are essential, optional, or safely failing in the selected build?
10. Does the guest have enough CPU time for uninterrupted audio under the selected QEMU configuration?
11. Is capture unnecessary for the agreed vanilla milestone? Treat voice-chat mods as a separate scope.
12. What source and notice package will accompany any distributed OpenAL port or system image?

### 10.2 Network and tool limits

Official Mojang metadata, client artifacts, the asset index, and the Linux OpenAL native JAR were reachable. GitHub release records, commit records, comparisons, and pinned raw sources were also reachable.

Access to `https://www.jcraft.com/jorbis/` was denied. This research did not retry that request. JOrbis findings therefore rely on Mojang's metadata and the client's direct JOrbis call sites. This note does not independently audit JOrbis licensing or upstream release history.

A request to `https://www.minecraft.net/en-us/eula` timed out. The release-notes page was reachable. The current EULA remains a separate review task.

Some initial OpenAL example requests used `.cpp` paths and returned HTTP 404. The upstream tree identified the actual `.c` paths. Those corrected sources were reachable.

The host has `java` and `javap` launcher stubs, but no working Java runtime. `javap` failed with “Unable to locate a Java Runtime.” Selected class inspection instead used a local class-file reader. No JVM or native execution supports this report.

The artifact inspection checked hashes, JAR contents, ELF dependencies, version strings, class references, and selected bytecode calls. It did not enumerate every code path or establish a complete syscall contract.

This task created only `os/audio-plan.md`. Downloads and inspection material stayed in the tool's temporary directory. The parent investigation also found no `qemu-system-x86_64` executable on the host's current `PATH`. No guest playback test ran.

## 11. Primary-source index

Minecraft artifact links are content-addressed where Mojang provides that form. Library artifact links have explicit versions and metadata hashes. Upstream source links use exact commits where possible.

### Minecraft and Mojang artifacts

- **M1:** [Official version manifest][M1]. Mutable discovery document. Observed release `26.3` on the research date.
- **M2:** [26.3 metadata cited by `context.md`][M2]. Package SHA-1 `9f67e10ed013deeaad20ac3c800652765d493408`.
- **M3:** [26.3 metadata selected by the observed manifest][M3]. Package SHA-1 `ead839cbccf0ddf013c3f935f2840080b5cb0d26`.
- **M4:** [Official Minecraft 26.3 release notes][M4]. See “Windowing and Input Backend.”
- **M5:** [Official 26.3 client JAR][M5]. SHA-1 `e877b6a07acd633fb3bb475002175cec036e7b87`. Relevant classes and methods appear in section 3.
- **M6:** [Current pinned asset index 34][M6]. SHA-1 `f3df28b441565ca4e5deb9cda856d90df62e1433`.
- **M7:** [Official LWJGL OpenAL 3.4.3 Linux native JAR][M7]. SHA-1 `7daa62f9f7b38b30e8a3d3bc7069e9b2e3cd52f0`.

### LWJGL

- **L1:** [LWJGL 3.4.3 release][L1]. The [annotated tag record][L1TAG] resolves to commit `30fac9b95f99cda97312232be25ba55297bf9951`.
- **L2:** [Pinned `ALC.java`][L2]. See static initialization, `create`, and `SharedLibraryAL`, approximately lines 50–140.
- **L3:** [Pinned `Configuration.java`][L3]. See library paths, extraction settings, and `OPENAL_LIBRARY_NAME`, approximately lines 20–123 and 656–665.
- **L4:** [Pinned `Library.java`][L4]. See shared-library loading, absolute paths, extraction, and directory searches, approximately lines 200–386.
- **L5:** [Pinned LWJGL license][L5]. Covers LWJGL's own BSD-style terms.

### OpenAL Soft

Unless stated otherwise, these source links use the bundled revision `7f9c6de1162b1d4604b9a2f8bcd6c53021566221`.

- **O1:** [Bundled upstream commit][O1]. Commit date: July 9, 2026.
- **O2:** [Comparison against release 1.25.2][O2]. Reports eleven commits ahead.
- **O3:** [Official OpenAL Soft overview and release page][O3]. Mutable documentation. Describes software audio features and backends.
- **O4:** [Pinned `CMakeLists.txt`][O4]. See language requirements, backend options, runtime loading, HRTF data, and example dependencies.
- **O5:** [Pinned backend interface, `alc/backends/base.h`][O5]. See `BackendBase` and `BackendFactory`.
- **O6:** [Pinned `alc/alc.cpp`][O6]. See the backend registry near lines 234–288 and selection near lines 618–710.
- **O7:** [Pinned null backend][O7]. See thread pacing, playback-only support, and lifecycle methods.
- **O8:** [Pinned backend defaults, `alc/backends/base.cpp`][O8]. See reset and latency behavior near lines 23–50.
- **O9:** [Pinned OSS backend][O9]. See playback transfer, format setup, and stop behavior near lines 290–456.
- **O10:** [Pinned SDL3 backend][O10]. See sample submission near lines 180–195 and audio initialization near lines 531–539.
- **O11:** [Pinned mixer, `alc/alu.cpp`][O11]. See software rendering and final output conversion near lines 2395–2499.
- **O12:** [Pinned `alsoftrc.sample`][O12]. Documents backend selection, formats, spatialization controls, priority, and file output.
- **O13:** [Pinned environment-variable documentation][O13]. Documents `ALSOFT_DRIVERS`, logging, and configuration overrides.
- **O14:** [Official `ALC_SOFT_loopback` extension specification][O14]. The [pinned implementation][O14IMPL] appears near lines 3384–3507.
- **O15:** [Pinned OpenAL Soft `COPYING`][O15]. GNU Library General Public License version 2.
- **O16:** [Pinned `core/helpers.cpp`][O16]. See Linux scheduling and RTKit behavior near lines 378–495.
- **O17:** Pinned third-party notices: [PFFFT][O17P], [GSL][O17G], and [fmt][O17F].
- **O18:** Pinned probes and examples: [`openal-info`][O18I], [`alplay`][O18P], [`alstream`][O18S], and [`alloopback`][O18L].

[M1]: https://piston-meta.mojang.com/mc/game/version_manifest_v2.json
[M2]: https://piston-meta.mojang.com/v1/packages/9f67e10ed013deeaad20ac3c800652765d493408/26.3.json
[M3]: https://piston-meta.mojang.com/v1/packages/ead839cbccf0ddf013c3f935f2840080b5cb0d26/26.3.json
[M4]: https://www.minecraft.net/en-us/article/minecraft-java-edition-26-3
[M5]: https://piston-data.mojang.com/v1/objects/e877b6a07acd633fb3bb475002175cec036e7b87/client.jar
[M6]: https://piston-meta.mojang.com/v1/packages/f3df28b441565ca4e5deb9cda856d90df62e1433/34.json
[M7]: https://libraries.minecraft.net/org/lwjgl/lwjgl-openal/3.4.3/lwjgl-openal-3.4.3-natives-linux.jar
[L1]: https://github.com/LWJGL/lwjgl3/releases/tag/3.4.3
[L1TAG]: https://api.github.com/repos/LWJGL/lwjgl3/git/tags/e33a7d99bf6e4cdc2c6e893fab6d18d16b0e5b8c
[L2]: https://github.com/LWJGL/lwjgl3/blob/30fac9b95f99cda97312232be25ba55297bf9951/modules/lwjgl/openal/src/main/java/org/lwjgl/openal/ALC.java
[L3]: https://github.com/LWJGL/lwjgl3/blob/30fac9b95f99cda97312232be25ba55297bf9951/modules/lwjgl/core/src/main/java/org/lwjgl/system/Configuration.java
[L4]: https://github.com/LWJGL/lwjgl3/blob/30fac9b95f99cda97312232be25ba55297bf9951/modules/lwjgl/core/src/main/java/org/lwjgl/system/Library.java
[L5]: https://github.com/LWJGL/lwjgl3/blob/30fac9b95f99cda97312232be25ba55297bf9951/LICENSE.md
[O1]: https://github.com/kcat/openal-soft/commit/7f9c6de1162b1d4604b9a2f8bcd6c53021566221
[O2]: https://github.com/kcat/openal-soft/compare/1.25.2...7f9c6de1162b1d4604b9a2f8bcd6c53021566221
[O3]: https://openal-soft.org/
[O4]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/CMakeLists.txt
[O5]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/base.h
[O6]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/alc.cpp
[O7]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/null.cpp
[O8]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/base.cpp
[O9]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/oss.cpp
[O10]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/backends/sdl3.cpp
[O11]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/alu.cpp
[O12]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alsoftrc.sample
[O13]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/docs/env-vars.txt
[O14]: https://openal-soft.org/openal-extensions/SOFT_loopback.txt
[O14IMPL]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/alc/alc.cpp#L3384-L3507
[O15]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/COPYING
[O16]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/core/helpers.cpp
[O17P]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/LICENSE-pffft
[O17G]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/gsl/LICENSE
[O17F]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/fmt-11.2.0/LICENSE
[O18I]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/utils/openal-info.c
[O18P]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/examples/alplay.c
[O18S]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/examples/alstream.c
[O18L]: https://github.com/kcat/openal-soft/blob/7f9c6de1162b1d4604b9a2f8bcd6c53021566221/examples/alloopback.c

## 12. Complete architecture and choices

### 12.1 The proposed path

```mermaid
flowchart TD
    A[Minecraft sound events and assets] --> B[Java and JOrbis decode audio]
    B --> C[LWJGL OpenAL bindings]
    C --> D[OpenAL Soft mixes and spatializes sources]
    D --> E[Custom OpenAL Soft playback backend]
    E --> F[Kernel PCM device and bounded queue]
    F --> G[Kernel AC97 driver and DMA buffers]
    G --> H[QEMU AC97 device model]
    H --> I[QEMU host audio backend]
    I --> J[Host speakers or WAV capture]
```

There are two custom components: a kernel playback path and an OpenAL Soft playback backend. A sound-card driver alone does not connect the game to that card.

There are also three different interfaces:

| Interface | Purpose | Initial choice |
|---|---|---|
| OpenAL C API | Preserves the game's sound-engine behavior | Reuse OpenAL Soft and the matching LWJGL bindings |
| Guest playback ABI | Moves final PCM from user space into the kernel | One project-specific device with writes and a few controls |
| Hardware interface | Moves kernel buffers into QEMU's sound model | Intel 82801AA AC97 DMA |

ALSA is not a hardware interface. Virtio-sound is not a Linux application ABI. Neither choice requires the other.

The host's CoreAudio interface exists below QEMU, outside the guest. The Linux guest does not need a CoreAudio port. [Q1] [Q4]

### 12.2 Hardware choice

| Candidate | Work needed here | Recommendation |
|---|---|---|
| QEMU AC97 | PCI I/O BAR support, small codec setup, 32-entry DMA descriptor list, completion service | Best standalone first target with the current code |
| virtio-sound | Shared modern virtio PCI transport, virtqueues, feature negotiation, sound control messages, PCM messages | Prefer after the team proves its shared virtio transport |
| Intel HDA | MMIO controller, codec commands and routing, stream descriptors, DMA and completion service | Reasonable later target. More codec setup than this milestone needs |
| PC speaker | PIT-driven tone output, not the required ordinary stereo PCM path | Useful only as a separate hardware exercise |

This comparison is an engineering judgment, not a measured implementation-cost ranking. AC97 has an older interface, but QEMU exposes it directly and provides inspectable source. [Q2] [Q3]

HDA separates the controller from codecs and their routing. The Linux documentation shows the extra controller, codec, pin, and amplifier concerns. [Q7]

Virtio-sound uses device ID 25 and four queues: control, event, playback, and capture. Its PCM lifecycle includes parameter setup, prepare, start, stop, and release. It still requires ownership, completion, buffering, and error handling. [Q5]

If the team already tests virtio-blk or virtio-net, reuse that transport. Do not write independent PCI capability and virtqueue code for sound.

If the team only plans virtio, do not treat that plan as an available dependency. The current PCI code is not a virtio transport.

### 12.3 Guest playback ABI choice

| Strategy | Benefit | Main cost |
|---|---|---|
| Custom PCM device plus custom OpenAL Soft backend | Small explicit contract. No guest sound server | Requires a maintained library patch and a tested loader override |
| OSS-compatible `/dev/dsp` plus OpenAL's OSS backend | Reuses an existing upstream playback backend | Must implement the exact OSS operations, control requests, waits, and timing behavior |
| ALSA-compatible devices plus stock `libasound` | Broader Linux audio compatibility | Adds ALSA control, parameter, state, transfer, readiness, and possibly mmap semantics |
| Guest PulseAudio or PipeWire | Supports broader desktop audio workflows | Adds client libraries, IPC, services, and their kernel dependencies |
| OpenAL Soft SDL3 backend plus custom SDL3 audio | Can share a broader SDL platform port | Adds an audio layer. The SDL video port does not supply it |

Choose the custom PCM path for this course milestone. Use OSS if unchanged library behavior becomes an explicit requirement and the team accepts its full contract. [O9]

The bundled object's OSS build support remains unverified. Upstream OSS source and missing direct dependencies do not prove which backends the artifact enables.

A custom OpenAL library leaves the client JAR and Java classes unchanged. It does not preserve every shipped native binary unchanged. Functional compatibility still needs runtime tests. Document that distinction before calling the result “unmodified Minecraft.”

If every native library must remain byte-for-byte unchanged, the custom-backend recommendation does not meet that constraint. Use a verified shipped backend and implement its expected interfaces instead.

## 13. What the repository already provides

These are source observations from this checkout. Paths are relative to the repository root, which the editor names `os`.

| Existing location | Observation | Audio implication |
|---|---|---|
| `kernel/io/pci.cc:40–51` | Serialized PCI configuration reads and writes exist | Reuse discovery and configuration access |
| `kernel/io/pci.cc:58–84` | `Function::bar` asserts that a BAR describes memory, not I/O ports | Calling it on AC97 BAR0 or BAR1 would assert |
| `kernel/memory/physmem.h:98–115` | The allocator supplies individual 4 KiB frames | A descriptor page and individual period pages can use existing allocations |
| `kernel/structures/pcb.h:39–56` | `OpenFile` has virtual reads and writes, with SEEKING, CONSOLE, and PIPE types | Add a playback device without treating it as a regular file |
| `kernel/structures/pcb.h:151–269` | Pipes use a bounded queue, a lock, and readable/writable events | Reuse the synchronization pattern, not the pipe's byte-stream semantics blindly |
| `kernel/async/event.h` | Wait registration and trigger require the predicate's shared lock | Use this discipline to avoid missed writer wakeups |
| `kernel/syscall.cc:181–199` | Generic I/O uses a 4 KiB bounce buffer and handles user-copy faults | Do not retain its temporary pointer for later DMA |
| `kernel/syscall.cc:516–565` | Open currently resolves an ext2 node and returns a `SeekingFile` | A pathname alone will not create a live audio endpoint |
| `kernel/structures/idt.cc:38–46` | The legacy PIC is masked | A PCI interrupt handler needs actual routing work |
| `kernel/structures/pcb.cc:517–558` | User resume arms a one-shot APIC quantum. The timer handler ignores kernel-mode service | No continuous audio service tick exists here |
| `kernel/structures/pcb.cc:38–66` | Sleepers use TSC deadlines | A timed kernel service can reuse this mechanism after progress tests |
| `kernel/lib/handle_queue.cc:129–149` | The scheduler polls sleepers before ready work | A kernel audio worker can fit this model. Its service delay still needs measurement |
| `kernel/machine/machine.S` | Context paths use `fxsave64` and `fxrstor64` | Audit SIMD requirements before enabling more CPU features |
| `Makefile:96–129` and `run_qemu:5–12` | QEMU uses q35 and TCG. Neither path explicitly adds a sound device or audio backend | Both automated and interactive launch paths need audio options |

The repository uses `kernel/...`, not the `kernel/kernel/...` prefix reported in the primer. Use the current paths when assigning work.

### 13.1 Proposed implementation locations

The following are suggested new files, not files created by this research:

- `kernel/io/ac97.h` and `kernel/io/ac97.cc`: device discovery, codec setup, DMA descriptors, completion, and reset.
- `kernel/io/audio.h` and `kernel/io/audio.cc`: playback ownership, queue state, control operations, and counters.
- A shared user/kernel audio ABI header: fixed-width structures, version, format, controls, and documented units.
- A static audio test in the existing `.dir` test convention.
- A separate user-space OpenAL Soft source/build area, using the team's chosen dependency convention.

Keep PCI address discovery in the PCI module. Keep descriptor ownership in the AC97 driver. Keep Minecraft identifiers outside the kernel.

Extend `kernel/io/pci.h` and `kernel/io/pci.cc` with a distinct I/O-BAR operation or a correctly tagged BAR result. Preserve the memory-BAR behavior used by the ramdisk.

For the first device endpoint, coordinate with the files group. A narrow open-time device dispatcher is acceptable. A separate persistent fake ext2 audio file is not.

A later general device filesystem can replace the open-time dispatcher without changing the PCM contract.

## 14. QEMU and host audio

### 14.1 Configure both sides explicitly

QEMU distinguishes the guest sound device from the host audio backend. Add both. Do not rely on default backend selection. [Q1]

For the preferred Linux development environment, start with these proposed file-capture flags:

```sh
-audiodev wav,id=sound0,path=build/audio.wav,out.frequency=48000,out.channels=2,out.format=s16
-device AC97,audiodev=sound0
```

These flags supplement the existing machine, boot image, ramdisk, and serial options. They are not a complete boot command. WAV capture needs neither a desktop audio service nor accessible speakers. [Q1] [Q2]

After capture passes, select an available Linux host backend, such as `pa`, `pipewire`, or `alsa`. Query the actual build first. A remote lab session might not have a usable desktop audio server or access to a speaker device. Copy the WAV artifact to a machine where you can inspect and hear it.

For optional QEMU use directly on macOS, the corresponding live-output fragment is:

```sh
-audiodev coreaudio,id=sound0,out.frequency=48000,out.channels=2,out.format=s16
-device AC97,audiodev=sound0
```

The guest still sees AC97. Only QEMU's host output path changes. [Q1] [Q2]

Keep `-nographic` for initial audio tests. It disables graphical output, not explicitly configured audio. No framebuffer or graphical window is necessary for a tone test. [Q1]

Before use, check the actual emulator build:

```sh
qemu-system-x86_64 --version
qemu-system-x86_64 -audiodev help
qemu-system-x86_64 -device AC97,help
qemu-system-x86_64 -device virtio-sound-pci,help
```

These discovery commands were not run here because QEMU is absent from the current `PATH`. Check the course-provided executable separately if that path exists in the team's execution environment.

Share configurable audio flags between the Makefile and `run_qemu`. Preserve COM1 diagnostics and COM2 test output. Give parallel tests separate capture paths.

Keep audio opt-in for unrelated tests. Headless CI can use WAV capture without access to a host speaker device.

### 14.2 Docker changes which host backend exists

A Linux QEMU process inside Docker does not have macOS CoreAudio just because Docker runs on a Mac. For that environment, start with WAV output. Add live host-audio forwarding only as a separate integration task.

A direct macOS QEMU process can use CoreAudio if its build enables that backend. QEMU documents CoreAudio as macOS-only and playback-only. [Q1]

A QEMU process on an x86 Linux development machine can use its available Linux audio backend or WAV capture. No guest network stack is necessary for local playback.

### 14.3 Linux development and acceleration

On the Linux development machine, check these facts first:

```sh
uname -m
ls -l /dev/kvm
qemu-system-x86_64 -accel help
qemu-system-x86_64 --version
```

An `x86_64` result gives a matching host architecture. The KVM device must also exist and permit access. Lab policy, virtualization settings, or container isolation can prevent access even when the host CPU supports virtualization.

With working KVM access, use the Makefile's `QEMU_ACCEL=kvm` override. Check that the selected CPU model exposes the kernel's required features. `QEMU_CPU=host` is a candidate for KVM, not a setting for TCG.

Do not assume that every UTCS machine grants KVM access. If access is unavailable, use TCG or another approved development host. Do not change shared-machine policy to enable it.

A matching Linux host also permits native x86 builds and native strace for OpenAL probes. That removes the need for cross-architecture tracing during ordinary user-space development. The custom kernel still runs as a QEMU guest.

For optional local Mac testing, Apple Silicon cannot use HVF to accelerate this x86-64 guest. QEMU allows HVF for ARM guests on ARM hosts and x86-64 guests on x86-64 hosts. [Q6]

The primer's “use KVM/HVF where allowed” advice needs this architecture qualification. Prefer x86 Linux with KVM for the full-client integration baseline.

### 14.4 Separate two kinds of capture

OpenAL Soft's `wave` backend captures the user-space mix. It bypasses the kernel playback endpoint and sound-card driver. [O13]

QEMU's `wav` backend captures output from the emulated sound card. It tests the kernel endpoint and hardware driver. The capture file lives on the host, not the guest ramdisk. [Q1] [Q2]

Sixty seconds of this raw PCM uses 11.52 MB before its header. That exceeds the current guest filesystem's usable space. Keep long captures on the host or enlarge guest storage before using OpenAL's file writer.

A valid QEMU WAV file proves more of the transport path. It still does not prove low live latency or adequate CPU capacity under game load.

Exit QEMU normally when possible so the file writer can finalize its header. Inspect format, duration, channel order, amplitude, and silence intervals. Avoid bit-exact assumptions if QEMU resamples or scales the stream.

## 15. AC97 driver design

### 15.1 Exact target

Target QEMU's `AC97` device, which models the Intel 82801AA controller. Its PCI identity is `8086:2415`. Do not assume a fixed bus/device/function address. [Q2] [Q3]

AC97 names an audio codec/link family. The bus-master registers in this section belong to the Intel controller model. Another AC97 controller can have a different interface.

QEMU registers BAR0 and BAR1 as I/O-port BARs. BAR0 exposes native audio mixer registers. BAR1 exposes native audio bus-master registers. These are not pointers to memory. [Q2]

Use the PCI-assigned port bases. Check the BAR type and range. Enable PCI I/O decoding and bus mastering while preserving other command bits. [Q8]

The existing PCI writer accepts aligned 32-bit accesses. When updating the 16-bit command field, do not write captured status bits back as ones. PCI status contains write-one-to-clear fields.

For polling tests, keep the device's completion interrupts disabled. Configure PCI INTx masking deliberately. Do not assume the masked legacy PIC also prevents IOAPIC delivery. [Q8]

### 15.2 Initial format

Use 48,000 frames per second, two channels, signed 16-bit little-endian samples. QEMU's AC97 output voice uses stereo S16_LE. Its codec reset rate is 48 kHz. [Q2]

Leave format conversion and resampling to OpenAL Soft. A 44.1 kHz asset does not require a 44.1 kHz kernel endpoint.

Unmute both the codec's master volume and PCM output volume. QEMU resets these controls to muted values. A working DMA engine can therefore produce silence. [Q2]

For a first signal, use a quiet integer-generated waveform. Avoid floating-point work in the kernel or interrupt handler. A precomputed PCM array also works.

### 15.3 PCM-out register map

Offsets below are relative to the native audio bus-master BAR, not PCI configuration space. Access width matters. [Q2] [Q3]

| Offset | Register | Access width | Purpose |
|---|---|---|---|
| `0x10` | PCM-out BDBAR | 32 bits | Guest-physical descriptor-list address |
| `0x14` | PCM-out CIV | 8 bits | Current descriptor index |
| `0x15` | PCM-out LVI | 8 bits | Last valid descriptor index |
| `0x16` | PCM-out SR | 16 bits | Completion, halted, and error status |
| `0x18` | PCM-out PICB | 16 bits | Remaining 16-bit sample values in the current buffer |
| `0x1a` | PCM-out PIV | 8 bits | Prefetched descriptor index |
| `0x1b` | PCM-out CR | 8 bits | Run, reset, and interrupt control |
| `0x2c` | Global control | 32 bits | Link/controller control |
| `0x30` | Global status | 32 bits | Codec-ready and global status |

Mixer offsets use the other BAR. Master volume is `0x02`. PCM output volume is `0x18`. Front DAC rate is `0x2c`. [Q2]

Use bounded timeouts for reset and ready checks. Do not turn an absent or unresponsive device into an infinite kernel loop.

QEMU's global-reset emulation contains TODOs in the inspected release. Follow the controller specification and compare emulator behavior rather than treating QEMU shortcuts as portable hardware rules. [Q2]

### 15.4 DMA memory and descriptor units

QEMU fetches a descriptor from `BDBAR + CIV * 8`. Each descriptor has two little-endian 32-bit words. The first holds the buffer's guest-physical address. The second holds length and control flags. [Q2]

The descriptor list has 32 entries. The length field counts 16-bit sample values, not bytes and not stereo frames. Bit 31 requests completion status/interrupt behavior. Bit 30 selects a last-buffer underrun policy. [Q2] [Q3]

For one full 4 KiB audio page:

```text
bytes              = 4096
bytes per frame    = 2 channels * 2 bytes = 4
frames             = 4096 / 4 = 1024
descriptor length  = 4096 / 2 = 2048 sample values
period duration    = 1024 / 48000 = 21.333... ms
```

Writing `4096` into the length field would describe 8192 bytes. Writing `1024` would describe 2048 bytes. Both errors can corrupt playback or expose unrelated memory.

Use page-aligned descriptor storage and page-aligned period buffers. This exceeds the model's basic alignment needs and makes ownership simple. Each buffer must remain physically contiguous for its descriptor's length. [Q2]

The AC97 DMA addresses are 32-bit. Allocate the entire descriptor list and each buffer below 4 GiB. Check the full address range, not only its first byte. [Q2]

The current allocator has no explicit low-DMA allocation API. With larger guest RAM, an unconstrained frame allocation can violate the device's address limit. Add a constrained allocator or reserve a small low-memory pool.

Use guest-physical addresses, not high-half kernel addresses. The host process's virtual or physical addresses have no place in the guest descriptors.

For this target without a guest IOMMU, those DMA addresses refer to guest RAM. A later IOMMU design needs an explicit DMA mapping contract.

### 15.5 Ownership and completion

Track each period through explicit states:

```text
FREE -> FILLING -> READY -> DEVICE_OWNED -> FREE
```

These are proposed software states. They prevent the writer from overwriting audio that QEMU can still read.

Before publishing a period, initialize its complete payload and descriptor. Use suitable compiler/CPU ordering before updating the hardware-visible valid range or starting DMA.

Cache-coherent x86 RAM does not remove descriptor publication or ownership rules. `volatile` alone does not implement a lock or DMA publication protocol.

Do not write an active or prefetched descriptor. Reclaim it only after hardware progress proves completion. Use status to distinguish an active current descriptor from a halted, completed last descriptor. [Q2] [Q3]

Track logical completion counts as well as modulo-32 indices. A completion status bit is not a count of every descriptor the device consumed.

A service pass can observe several completed periods. Reclaim all proven completions, acknowledge applicable write-one-to-clear status, and wake blocked writers.

Read CIV, PICB, and CIV again when computing position. Retry if the descriptor changed during the read. Linux's reference driver also stabilizes the current-buffer observation. [Q3]

Keep partially consumed periods device-owned. Do not reclaim a whole page just because PICB decreased.

AC97 does not give you an endless automatically valid ring. LVI marks the last published descriptor. The device halts when it consumes that descriptor. The driver must extend valid work and handle restart. [Q2]

For underruns, prefer silence over indefinite repetition of stale audio. Detect halted playback, count the underrun, refill valid work, and restart deliberately. [Q2]

### 15.6 Initialization and cleanup order

A useful implementation order is:

1. Find the controller through PCI.
2. Validate both I/O BARs.
3. Enable I/O decoding and bus mastering.
4. Disable unwanted interrupt sources.
5. Reset and check the controller and codec with bounded waits.
6. Establish the fixed output format.
7. Set safe codec volume levels.
8. Allocate and zero low-DMA storage.
9. Fill initial period payloads and descriptors.
10. Publish the initial valid range.
11. Start PCM-out DMA.
12. Service completions until the stream stops.

For shutdown, first stop DMA. Then confirm that the device no longer owns the buffers. Only then release or reuse memory. A close, process exit, or failed startup must follow the same ownership rule.

Keep initialization errors separate: absent device, bad BAR, allocation failure, codec timeout, and stalled DMA need different diagnostics.

## 16. Proposed kernel playback contract

### 16.1 First endpoint

Use `/dev/audio0` as a proposed project-specific name. It is not an ALSA device and not an OSS `/dev/dsp` implementation.

Expose one playback stream with one writer. Return `EBUSY` for a second independent open. `dup` can share the existing open description according to the team's descriptor rules.

Use a fixed contract:

| Property | Initial definition |
|---|---|
| Direction | Playback only |
| Encoding | Signed 16-bit little-endian PCM |
| Channel order | Interleaved left, right |
| Frame rate | 48,000 frames per second |
| Frame width | Four bytes |
| Transfer unit | `write` takes and returns bytes, always in complete frames |
| Queue size | Fixed and bounded, reported by a query |
| Start | Auto-start after normal prefill or a bounded startup timeout for shorter input |
| Queue full | Suspend the writer until space or a terminal condition |
| Empty queue | Silence and defined recovery, never stale application-memory output |
| Last descriptor close | Abort queued playback and stop safely, independent of in-flight operation references |
| Unsupported mmap | Return a documented error, rather than mapping DMA memory |
| Unknown control | Return `ENOTTY` |

No WAV header belongs in a PCM write. The endpoint receives sample bytes only.

Reject a nonzero write length that is not divisible by four. If no complete frame transfers, return an error rather than positive progress of less than one frame.

Do not leave a short stream below the normal prefill threshold indefinitely. Use a bounded startup timeout. At that deadline, publish any partial period with zero padding. Count submitted application frames separately from inserted silence. Preserve the order and timing of later application frames.

Validate user ranges and handle faults without publishing incomplete frames. The generic bounce-copy helper can produce a partial user copy. It needs careful adaptation for this frame contract.

### 16.2 Small control surface

Define a versioned ABI header with fixed-width fields, explicit sizes, and reserved fields. Do not share raw C++ objects or hardware descriptor layouts with user space.

The first controls should cover these operations:

| Proposed operation | Meaning |
|---|---|
| Get information/status | Reports ABI version, fixed format, capacity, queued frames, device-consumed frames, underruns, and state |
| Stop/reset | Stops the stream, discards pending audio, and wakes blocked writers |
| Start/rearm | Starts a new stream generation after stop/reset, with fresh prefill |

A later explicit drain operation can wait for submitted guest audio to leave the device queue. Give it cancellation and a timeout. Do not make final close depend on an indefinite drain.

These controls require a small `ioctl` dispatch path or an equivalent agreed control interface. The existing kernel does not already supply that audio interface.

Report all queue and position values in frames. Keep the normal `write` return unit in bytes. Document whether a timestamp describes guest device consumption or another boundary.

Device-consumed frames do not equal sound presented at the physical speaker. QEMU and the host can hold additional buffered audio.

### 16.3 Backpressure and stop

A successful write means the kernel accepted the returned bytes into owned, bounded storage. It does not mean the listener already heard them.

A full queue must suspend the writer without busy-waiting. A device failure must wake it. A stop request must also wake it.

For a simple stop policy, return the accepted byte count if the write made progress. Otherwise, return a documented terminal error such as `EPIPE`. Further writes fail until rearm.

Do not rely on destroying an `OpenFile` to cancel a blocked write. An in-flight operation can retain the open description. Use an explicit stop state and wakeup.

Define last close as the last descriptor-table reference, not the last object reference. The descriptor layer must notify the endpoint when that count reaches zero. A blocked operation can then finish before the object and DMA storage disappear. Process exit must use the same notification path.

The backend should use explicit stop before joining its writer. Last-descriptor cancellation supplies cleanup for unexpected exit or descriptor closure.

Check the queue predicate and register the wait under the same lock. Recheck after every wakeup. Do not hold that lock across user-memory faults.

A worker or interrupt handler must not need a lock that the stopped writer holds while it sleeps. Keep waits outside hardware-critical sections.

Use a generation counter during reset/rearm. A stale waiter or completion must not publish work into a new stream.

A first blocking-only backend does not inherently need poll or epoll. If the design later adds nonblocking writes, implement `O_NONBLOCK`, `EAGAIN`, and truthful writable readiness together.

### 16.4 Copy first, map later

The raw data rate is only 192,000 bytes per second. One or two bounded copies are reasonable initial costs.

Copy user samples into kernel-owned DMA periods. Do not give AC97 a pointer into the syscall bounce buffer or ordinary pageable user memory.

This design avoids user mapping lifetime, writable descriptors, pinning, copy-on-write, and process-exit hazards in the first version.

A future mmap ring can improve efficiency if measurements justify it. It should not block the first audible result.

## 17. Buffering, timing, and scheduling

### 17.1 Initial budget

At 48 kHz stereo S16_LE:

```text
byte rate                  = 48000 * 2 * 2 = 192000 bytes/second
one 4096-byte period        = 1024 frames = 21.333... ms
four queued periods        = 4096 frames = 85.333... ms
eight queued periods       = 8192 frames = 170.666... ms
all 32 period pages         = 128 KiB = 682.666... ms
one descriptor page         = 4 KiB, including unused padding
```

These values are arithmetic, not measured latency. Actual end-to-end latency also includes OpenAL blocks, QEMU queues, host queues, and scheduling delays.

Start with four to eight valid queued periods. Use the larger prefill under TCG if needed. Keep the queue bounded.

One simple allocation layout reserves a descriptor page and 32 period pages. Each descriptor then has a permanent page address. Only four to eight entries need valid queued content at once.

This layout uses about 132 KiB before software metadata. It avoids a multi-page physically contiguous sample allocation. It does not replace the need for low-DMA addresses.

Do not queue all 32 periods merely because storage exists. A 683 ms device queue would make interactive effects visibly late.

### 17.2 Service progress

For the first driver, poll completions from a dedicated kernel worker with a bounded service interval. Five milliseconds is a proposed starting target, not a proven kernel guarantee.

Use the existing TSC-deadline sleeper and scheduler where practical. Give exactly one worker responsibility for device progress, or serialize multiple callers explicitly.

Test progress while all user threads sleep or block in writes. Also test progress while user threads consume every available CPU.

The current one-shot preemption timer does not run as a general periodic audio tick. Adding a call only to its user-mode handler would leave service gaps.

If a future timer interrupt requests service, keep the interrupt handler short. Defer copies, queue management, and diagnostics to ordinary kernel execution.

If completion detection causes the measured delay, consider proper device interrupts. AC97 uses PCI INTx. Configure routing, handling, acknowledgement, and scheduler wakeup. An IDT entry alone is insufficient. [Q2]

Interrupts do not fix deferred-worker starvation or long interrupt-disabled sections. Measure the maximum service gap against the remaining queued playback time. Both polling and interrupt designs must meet that budget under load.

A polled driver can be a valid first milestone. It is not evidence that IRQ latency or idle behavior works.

### 17.3 Pacing and overload

Let device consumption create queue space. Use that space to pace the OpenAL backend. Do not render unlimited audio and append it to an unbounded software queue.

Do not derive the consumption position from “time since write” alone. Read hardware progress and maintain software accounting.

If the guest CPU cannot produce audio as fast as playback consumes it, larger buffers only delay failure. TCG, interpreted Java, and software graphics can compete for the same host resources.

Start without HRTF or extra effects. Keep ordinary stereo positional audio. Enable more processing only after the long-stream and load tests pass.

Lowering output rate or OpenAL quality later requires a measured tradeoff. Do not silently change playback speed to conceal a rate mismatch.

### 17.4 SIMD context safety

OpenAL Soft performs substantial floating-point and SIMD work. The kernel's existing context paths save the x87/SSE state with FXSAVE.

FXSAVE does not preserve extended AVX state. Do not enable AVX for applications until the kernel correctly saves and restores that state. Match compile-time CPU flags to the supported state.

For initial probes, choose an x86-64 baseline build with supported SIMD. Avoid `-march=native` from a different Linux build machine.

If artifacts use runtime dispatch, verify that their OS-state checks reject unsupported paths. A working integer tone does not test SIMD context switching.

## 18. Milestones and acceptance tests

The stages below separate hardware, the guest ABI, native libraries, Java, and the game. They do not require one person to complete all the broader kernel work.

| Milestone | Deliverable | Pass condition | Main dependencies |
|---|---|---|---|
| M0. Freeze the contract | Device choice, exact format, controls, pinned versions, and test environment | Kernel and backend owners agree on one written ABI | No JVM or graphics dependency |
| M1. Prove the emulator route | Same QEMU card with a known-good Linux guest and WAV capture, then live output where available | A known signal produces the expected capture. Host output route is known | A suitable QEMU environment |
| M2. Enumerate the controller | PCI I/O BAR support and AC97 discovery | Logs show `8086:2415`, assigned ports, command bits, and sensible codec status | PCI and port I/O |
| M3. Play one finite buffer | Low-DMA allocation, codec setup, and one-shot PCM-out | Quiet left/right signal has correct speed and format in QEMU WAV | No user-space loader dependency |
| M4. Sustain kernel playback | Descriptor recycling, completion service, underrun recovery, stop/rearm | A 60-second stream passes ring wraps. Service progresses with blocked writers and saturated CPUs | Scheduler/service progress |
| M5. Expose the PCM device | Static program writes to the new endpoint | Normal and short streams play. Full queue blocks. Stop, last close, and exit cancel blocked writes | Files/open integration and user-copy safety |
| M6. Prove the OpenAL build on Linux | Pinned Linux x86-64 library and small C probe | Intended library loads. Required capabilities pass. Null/file diagnostics work | Matching build environment and runtime libraries |
| M6G. Prove the guest runtime | Same library and C probe on the custom kernel | Library load, context creation, null/file output, thread progress, and shutdown pass | Guest loader, libc, C++ runtime, threads, clocks, synchronization |
| M7. Connect the backend | Custom OpenAL backend uses the PCM endpoint | Generated OpenAL sources reach QEMU WAV. Stop cancels a blocked worker | M5 and M6G |
| M8. Prove the Java path | Small matching LWJGL test with explicit OpenAL override | Device/context creation, panning, queued streaming, and shutdown pass | Working JVM and JNI/LWJGL core |
| M9. Play actual assets | Pinned Ogg resource through the game's decode path | Decode and playback agree with a Linux baseline | Resource paths and JOrbis |
| M10. Integrate the client | UI effect, world effect, positional effect, and streamed music | Intended device appears in logs. Each sound class passes | The rendered client and asset system |
| M11. Test load and lifecycle | CPU/graphics load, reloads, repeated opens, process exit, and long playback | Bounded memory, bounded queue, no deadlock, measured underrun/latency results | Complete integration |

M1 is a host-routing control test. It does not prove the custom kernel. M3 is the first proof of the custom hardware path.

For M3, a preallocated signal can run entirely in kernel space. A static raw-syscall probe can then establish M5 before dynamic glibc or Java works.

M6 can progress on Linux in parallel with M2–M5. Use a controlled sink to test backend partial writes and cancellation before the guest endpoint exists.

Define an initial 60-second clean-stream criterion for M4 and a longer 10-minute criterion for M11. These are proposed acceptance durations, not completed tests.

### 18.1 Signal tests

Use different quiet tones in the two channels. Include silence boundaries and a short amplitude ramp to expose channel swaps, stale samples, and clicks.

Check these properties in captures:

1. The frame rate and sample encoding match the contract.
2. The signal's pitch matches the generated pitch.
3. The left and right channels remain distinct.
4. The duration matches the submitted frame count within understood startup and tail behavior.
5. The stream crosses descriptor index 31 without corruption.
6. A deliberately late producer creates defined silence and a counted underrun.
7. The next valid period resumes clean playback.

Keep volume low during hardware tests. Invalid signedness or stale memory can produce a loud signal.

### 18.2 ABI and ownership tests

Test zero-length writes, invalid pointers, unaligned frame lengths, partial transfers, full queues, and absent hardware. Test a single frame, a sub-period stream, and a final partial period. Check the startup deadline and silence-padding counters. Test stop/reset during each stage of a write.

Test repeated open/close cycles and process exit while DMA runs. Confirm that memory accounting returns to baseline. Confirm that no device accesses freed pages.

Test duplicate descriptors and last-descriptor closure while a queue-full write blocks. Test process exit in that same state. Test a second independent open. Test a stale waiter after stop/rearm.

If nonblocking I/O exists, test `EAGAIN` and readiness transitions. If a drain operation exists, test timeout and cancellation.

### 18.3 OpenAL and game tests

Start with a generated OpenAL buffer. Then test two simultaneous sources, listener movement, repeated short sounds, and a queued long stream.

Use mono input for a simple positional-source test. Test stereo music separately. Do not confuse output channel count with source spatialization behavior.

Confirm required extensions before the game starts. Do not advertise unsupported capture or device-event support. Confirm the game's alternative device tracker works.

For client integration, test a UI click, block interaction, moving source/listener, and streamed music. Test sound-device reload, settings changes, pause/resume, and exit.

Capture the same known signal through OpenAL `wave` and QEMU `wav` in separate runs. Differences localize faults above or below the PCM endpoint.

### 18.4 Observability

Record startup details once: PCI identity, BARs, format, DMA ranges, selected backend, library path, and buffer sizes.

Keep cheap counters during playback: submitted frames, consumed frames, queued frames, completed descriptors, underruns, restarts, blocked writers, and maximum service gap.

Measure queue depth over time. A slowly growing queue indicates drift or bad accounting. A falling queue can indicate producer starvation.

Do not print each sample or frame over serial. Serial output can cause the scheduling failure under investigation.

## 19. Risks, team dependencies, and limits

### 19.1 Main risks

| Risk | Typical symptom | Control |
|---|---|---|
| Only a hardware driver exists | Kernel tone works, Minecraft stays silent | Complete the OpenAL-to-device connection |
| Wrong output API assumption | SDL video changes have no effect on sound | Keep the verified OpenAL path |
| Wrong library loads | Stock backend probes appear instead of the custom device | Use explicit override and loader logs |
| Muted codec or missing host backend | DMA progresses but capture or speakers stay silent | Verify both codec volume controls and QEMU routing |
| I/O BAR passed to memory-BAR helper | Kernel assertion at device setup | Extend PCI BAR typing before using AC97 |
| Wrong length unit or physical address | Noise, truncated buffers, or memory exposure | Check frames, sample values, bytes, and low-DMA bounds |
| Descriptor reuse before completion | Repeated or torn audio | Enforce device ownership and prefetch rules |
| Missed wakeup or no service progress | Writer or shutdown hangs | Shared-lock predicate waits and an independent service path |
| Fixed-rate mismatch | Wrong pitch, growing queue, or periodic underruns | Use one output rate and correct resampling |
| TCG cannot sustain the workload | Tone passes, full client underruns | Measure under load and compare x86 KVM baseline |
| Incomplete SIMD state | Corruption after thread switches | Keep supported CPU paths or implement extended-state context support |
| Overly broad audio scope | No playable milestone by the deadline | Defer capture, full ALSA, sound servers, hotplug, and zero-copy |
| Redistribution conflicts | Public image includes restricted files | Separate port source and review licenses and course restrictions |

### 19.2 Team contracts

Audio-specific kernel work can proceed before graphics, networking, and Java. The final client audio test cannot precede a working client.

Coordinate these shared dependencies:

- **Files group:** device open dispatch, descriptor lifetime, the control path, errors, and close behavior.
- **Scheduler/syscall group:** timed service, writer wakeups, thread stop, clocks, and OpenAL runtime failures.
- **Memory group:** low-DMA allocation and safe DMA lifetime. A shared-memory playback ABI is not an initial dependency.
- **Virtio groups:** a single transport implementation if the team chooses virtio-sound later.
- **JVM group:** matching LWJGL modules, OpenAL override, library manifests, writable extraction paths, and resource assets.
- **Integration group:** configurable QEMU audio, unique WAV artifacts, waveform checks, and trace comparison.

The existing syscall traces do not include a rendered client's audio initialization. They are not an audio syscall inventory. Add a small native OpenAL probe trace and then a matching LWJGL trace.

Use native x86 Linux tracing, as the primer requires. Classify each failure as loader, runtime, optional priority probe, backend initialization, transfer, or lifecycle.

Do not implement a syscall solely because a probe called it. Do not return success for a missing operation whose semantics the caller needs.

### 19.3 Scope boundaries

For the first complete milestone, exclude microphone capture, voice-chat mods, multiple applications, a sound server, Bluetooth, surround output, hotplug, and physical Mac audio hardware.

No network support is necessary to play an installed local sound. The full game can still need networking for unrelated reasons.

A dedicated Minecraft server does not validate client playback. Keep server progress separate from audio milestones.

The 1.12.2 fallback changes the Java/LWJGL and loader boundary. It does not automatically remove PCM transport, DMA, queue, or timing work.

If time runs short, preserve M5 as a useful independent result: safe user-mode PCM playback through a tested virtual sound device. Keep full Minecraft sound as a later gate.

### 19.4 What this research did not prove

No kernel build, driver execution, OpenAL rebuild, JVM test, or playback test ran. The report combines source inspection, official-artifact inspection, arithmetic, and proposed designs.

QEMU was not available on this editor host's current `PATH`. No UTCS machine was inspected. The Linux machine's architecture, KVM access, emulator version, audio modules, and host routing remain unverified.

The hardware investigation inspected QEMU 10.2.0 and Linux 6.8 reference source. Current QEMU web documentation identified itself as 11.1.91. Pin the emulator used for implementation.

This note does not claim universal AC97 hardware support. Obtain the Intel 82801AA controller datasheet before targeting real hardware. The controller DMA interface needs that document, not only the AC97 codec specification.

The course kernel source also limits use to classroom projects. Check those terms before publishing copied kernel code or a system image.

## Kernel, emulator, and hardware source index

- **Q1:** [QEMU invocation documentation][Q1]. See `-audiodev`, CoreAudio, WAV, and `-nographic`. The page is mutable.
- **Q2:** [QEMU 10.2.0 AC97 device model][Q2] and [codec-register header][Q2H]. See `fetch_bd`, `open_voice`, `mixer_reset`, `nabm_writeb`, `transfer_audio`, and `ac97_realize`.
- **Q3:** [Linux 6.8 Intel ICH audio driver][Q3]. See register definitions, `snd_intel8x0_setup_periods`, interrupt progress, and position reads. This is reference behavior, not code to copy without license review.
- **Q4:** [QEMU virtio-sound documentation][Q4] and [pinned 10.2.0 documentation source][Q4P]. Describes the host backend and the actual `virtio-sound-pci` model name.
- **Q5:** [OASIS Virtio 1.3 specification][Q5]. See sections 2.7, 3.1, 4.1, and 5.14. The inspected document identifies itself as Committee Specification Draft 01, dated October 6, 2023.
- **Q6:** [QEMU 10.2.0 accelerator target configuration][Q6]. See lines 326–334 for host-architecture-specific HVF targets.
- **Q7:** [Linux HD-audio documentation][Q7]. Describes controller/codec separation, routing, DMA position, and interrupts.
- **Q8:** [Linux 6.8 PCI register definitions][Q8]. Identifies I/O-space enable, bus-master enable, and INTx disable bits.
- **Q9:** [QEMU 10.2.0 PCI device identifiers][Q9]. Defines Intel 82801AA audio as device `0x2415`.

The AC97 PCI identity uses Q2 and Q9. Register, descriptor, rate, mute, and completion claims use Q2 and Q3. Repository claims cite local paths in section 13.

[Q1]: https://www.qemu.org/docs/master/system/invocation.html
[Q2]: https://github.com/qemu/qemu/blob/v10.2.0/hw/audio/ac97.c
[Q2H]: https://github.com/qemu/qemu/blob/v10.2.0/hw/audio/ac97.h
[Q3]: https://github.com/torvalds/linux/blob/v6.8/sound/pci/intel8x0.c
[Q4]: https://www.qemu.org/docs/master/system/devices/virtio/virtio-snd.html
[Q4P]: https://github.com/qemu/qemu/blob/v10.2.0/docs/system/devices/virtio/virtio-snd.rst
[Q5]: https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html
[Q6]: https://github.com/qemu/qemu/blob/v10.2.0/meson.build#L326-L334
[Q7]: https://www.kernel.org/doc/html/latest/sound/hd-audio/notes.html
[Q8]: https://github.com/torvalds/linux/blob/v6.8/include/uapi/linux/pci_regs.h
[Q9]: https://github.com/qemu/qemu/blob/v10.2.0/include/hw/pci/pci_ids.h
