# OpenAL Soft `/dev/audio0` backend

This overlay targets OpenAL Soft commit `7f9c6de1162b1d4604b9a2f8bcd6c53021566221`, the revision identified for the Minecraft client in `docs/audio_plan.md`.

## Behavior

The registered backend name is `audio0`, and its single playback device is `OS /dev/audio0`. It provides playback only and fixes OpenAL Soft's final mix to the kernel ABI:

- 48,000 frames per second
- stereo
- signed 16-bit native-endian samples (little-endian on the x86-64 target)
- 1,024-frame render/write periods
- four periods for OpenAL Soft’s buffer-size estimate (not a measured DMA queue depth)

The mixer thread writes every rendered byte before reusing its buffer. Blocking kernel writes provide pacing. Partial writes and `EINTR` are retried. Other write failures call OpenAL Soft's disconnect path. `stop()` sets the worker's cancellation flag, issues the audio `STOP` ioctl, joins the worker, and closes the descriptor. A later `start()` reopens `/dev/audio0` with fresh software stream state. `STOP` rejects later writes on the old stream but does not flush submitted DMA or interrupt a write already waiting for DMA space. That wait is bounded by the driver’s timeout; immediate mute and precise hardware latency are not implemented.

## Apply to OpenAL Soft

```sh
git clone https://github.com/kcat/openal-soft.git openal-soft
git -C openal-soft checkout 7f9c6de1162b1d4604b9a2f8bcd6c53021566221
python3 ports/openal-soft/apply.py openal-soft
```

Apply the overlay to a dedicated checkout. The applicator verifies the pinned revision, checks its integration points before writing, and can be rerun with the same overlay. It refuses to overwrite a differing backend source file. It copies `audio0.cpp` and `audio0.h`, adds `HAVE_AUDIO0`, registers the `audio0` factory, and adds the `ALSOFT_BACKEND_AUDIO0` CMake option.

Configure the target build with at least:

```sh
cmake -S openal-soft -B openal-soft-build \
  -DALSOFT_BACKEND_AUDIO0=ON \
  -DALSOFT_ENABLE_MODULES=OFF \
  -DALSOFT_UTILS=OFF \
  -DALSOFT_EXAMPLES=OFF
cmake --build openal-soft-build --target OpenAL
```

A host build checks source compatibility only. For Minecraft, use the guest’s toolchain/sysroot to build both OpenAL Soft and the smoke program below, and package the resulting library and its runtime dependencies in the guest image.

## Guest smoke test before launching Minecraft

With `cc` set to the guest compiler, compile against the guest OpenAL Soft build:

```sh
cc -std=c11 -Wall -Wextra -Werror -Iopenal-soft/include \
  ports/openal-soft/smoke.c -Lopenal-soft-build -lopenal -o openal-audio0-smoke
```

Ensure the guest loader resolves `libopenal.so.1` to that build. Run `ALSOFT_DRIVERS=audio0 ALSOFT_LOGLEVEL=3 ./openal-audio0-smoke` inside the guest. The probe explicitly opens `OS /dev/audio0`, plays a tone through the public OpenAL API, closes the device, and repeats. Check the QEMU capture for both tones; the program’s exit status alone does not verify the output signal. For the repository launcher, set `QEMU_AUDIO=wav,path=ac97-test.wav` for capture or e.g. `QEMU_AUDIO=coreaudio` for live output on a host whose QEMU supports it. Keep Q35 and the AC’97 PCI address `0x5` if using another launcher.

After the probe passes, launch Java in the guest with:

```sh
ALSOFT_DRIVERS=audio0 ALSOFT_LOGLEVEL=3 \
java -Dorg.lwjgl.openal.libname=/absolute/path/to/libopenal.so ...
```

A list without a trailing comma intentionally prevents fallback to null or host backends.

## OS requirements beyond this backend

Building OpenAL Soft for the guest still requires a C++20 userspace toolchain and enough libc/libstdc++/thread support for OpenAL Soft itself. The backend additionally uses `open`, `write`, `close`, `ioctl`, `errno`, and `std::thread`. The repository's current minimal libc does not yet provide the complete runtime needed to execute OpenAL Soft or Minecraft; this overlay implements the audio-specific source integration.
