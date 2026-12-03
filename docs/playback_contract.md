# Playback contract, version 1 draft

This document describes the first audio interface in plain terms.
It is a proposal for both audio developers to approve.
It does not describe audio code that already exists.

The detailed design is in [audio_plan.md](audio_plan.md), especially sections 15 through 18.

## 1. What we are building

OpenAL Soft mixes Minecraft sounds into one stereo PCM stream.
Our kernel accepts that stream and sends it to the AC97 device.
The kernel does not decode sound files or mix Minecraft sound sources.

The first version supports one independent client.
It does not support recording, multiple applications, or direct user access to DMA memory.

## 2. Audio format

| Property | Rule |
|---|---|
| Device name | `/dev/audio0` |
| Direction | Playback only |
| Rate | 48,000 frames per second |
| Channels | Two: left and right |
| Sample format | Signed 16-bit little-endian |
| Channel order | `L0, R0, L1, R1, ...` |
| Frame size | Four bytes: one left sample and one right sample |
| Input | Raw PCM bytes, without a WAV header |

A frame is one moment of stereo audio.
A sample is one channel's value at that moment.
A DMA buffer contains many frames.

## 3. Open and ownership

- Open the device for output.
- Return `ENODEV` if the device is absent or cannot provide playback.
- Return `EBUSY` for a second independent open.
- Duplicated descriptors share the existing open description.
- Serialize concurrent writes through that open description.
- Allow stop to cancel a blocked write without acquiring its writer-serialization lock.

A successful open starts a fresh stream that accepts audio.
It does not immediately start DMA with empty buffers.

## 4. Write rules

`write()` takes a byte count and returns an accepted byte count.

- Return zero for a zero-length request.
- Reject a nonzero length that is not divisible by four with `EINVAL`.
- Do not accept data from a request with an invalid frame length.
- Return positive progress only in complete frames.
- Preserve the order of accepted frames.
- Copy accepted data into kernel-owned storage before reporting success.
- Never give DMA a pointer to user memory or a temporary syscall buffer.
- Handle user-copy faults without publishing incomplete frames.

A successful write means the kernel accepted the returned bytes.
It does not mean the listener has heard them.
A write can return fewer bytes than requested.
The caller must handle the unwritten suffix.

If an error occurs after partial progress, return the accepted byte count.
Otherwise, return the error.
Use `EFAULT` for a user-memory copy failure when no complete frame transfers.

Kernel error constants already contain the negative sign.
Libc converts these results to its normal error convention.

### Current kernel helper

The current `PlaybackState` helper does not expose a userspace device yet.
`write_frames(generation, source, frame_count)` takes a frame count and returns accepted bytes.
It accepts at most 1,024 frames into one period per call.
A larger request returns partial progress.
The caller retries the remaining frames.

A zero-frame request returns zero without allocating storage.
This also applies to a null source or a stopped stream.
A nonzero request requires readable kernel memory that remains valid until the call returns.
Do not pass user pointers directly to this helper.

Each occupied period reserves space for 1,024 frames, even when its valid audio is shorter.
`ConsumerBuffer.frame_count` reports only the valid audio.
`Snapshot.reserved_frames` reports allocated storage, not queued application frames.
Consumers must not read beyond the valid count.
Completion releases the entire period slot.

`write_period()` wraps `write_frames()` with a 1,024-frame request.
Do not mix the older count-only `reserve()` and `release()` operations with buffered writes on one instance.

Short submissions currently become ready without combining them into larger periods.
Startup timing, short-write batching, and hardware playback remain later work.

## 5. Capacity and startup

The queue has a fixed limit.
It must not grow when a writer produces audio faster than the device consumes it.
The limit includes application audio that the kernel accepted but the device has not consumed.
An outstanding reservation also uses capacity before the writer finishes its copy.

Proposed defaults for initial tests:

| Setting | Proposed value |
|---|---|
| Period size | 4,096 bytes, or 1,024 frames |
| Application queue limit | 4,096 frames, or 16,384 bytes |
| Normal prefill target | Four complete periods |
| Short-stream startup deadline | 25 ms after the first queued frame |

These values are starting choices, not measured latency guarantees.
Both developers must approve them before hardware integration.
The 32-entry hardware descriptor list does not require 32 periods of queued audio.

Start playback when the prefill target is ready.
If the startup deadline arrives first, start the available audio.
Zero-pad a partial period when necessary.
Count padding separately from application frames.
Keep later application frames in order.

Return capacity only when the storage is safe to reuse.
Partly used buffers and reservations can reduce immediately writable capacity.

If playback runs out of audio, use silence and count the underrun.
Do not repeat stale audio indefinitely.
Resume from fresh valid buffers when audio becomes available.

## 6. Wait and wakeup rules

If the queue has no writable capacity, suspend the writer.
Do not busy-wait for the device.

The writer waits for any of these conditions:

- Capacity becomes available.
- The stream stops.
- The device fails.
- The operation is cancelled.

Use the same lock for the capacity check, wait registration, state update, and notification.
Release that lock while the writer waits.
Recheck the conditions after each wakeup.
Do not hold this lock across user-memory faults.

A wakeup makes the writer runnable.
It does not reserve capacity for that writer.

## 7. Stop, rearm, and failure

### Stop/reset

1. Prevent new submissions to the current stream.
2. Wake blocked writers.
3. Stop the device through the driver.
4. Confirm that DMA can no longer access the old buffers.
5. Discard the remaining queued audio safely.

If a cancelled write accepted bytes, return that byte count.
If it accepted none, return `EPIPE`.
Further nonzero writes return `EPIPE` until rearm.
Repeated stop requests have the same effect as one stop request.

A stopped software flag alone does not prove that DMA has stopped.

### Start/rearm

Rearm starts a fresh stream after safe stop/reset.
Use a new generation number for that stream.
Reset its queue and prefill state.
Reject rearm on an active stream with `EBUSY`.
A fatal device failure requires driver recovery before a fresh open can succeed.

Old writers and old completions must not change the new stream.
Check both stream state and generation before publishing audio.
Serialize that check and publication against stop/reset.
An earlier generation check does not authorize a later hardware submission.

### Device failure

Wake blocked writers when the device fails.
Return accepted bytes if the write made progress.
Otherwise, return `ENODEV`.
Do not silently restart a failed stream.

## 8. Query rules

Query reports:

- Contract version and fixed audio format.
- Total capacity in frames.
- Queued application frames.
- Consumed application frames.
- Inserted silence and underrun counts.
- Stream state and generation.

Consumed frames describe guest-device progress, not presentation at the physical speakers.
QEMU and the host can buffer more audio.

Normal write results use bytes.
Queue and position fields use frames.
DMA descriptor length fields use a different hardware count.
Person 2 handles that conversion.

## 9. Close and process exit

Closing the last descriptor cancels the stream.
Process exit uses the same cancellation path.
Do not wait indefinitely for pending audio to finish.

Count descriptor references separately from references held by active operations.
A blocked write can keep its open object alive after the last descriptor closes.
Do not rely only on the object destructor to wake that write.

Keep the playback object alive until all active operations finish.
Stop DMA before releasing or reusing its memory.

## 10. Work split and driver agreement

Person 1 owns the program-facing interface, waiters, cancellation, and interrupt delivery integration.
Person 2 owns AC97 registers, DMA descriptors, buffer ownership, and proof of completion.

Before integration, agree on these facts:

- One module owns the authoritative DMA buffer state.
- Submission defines when the CPU gives ownership to the device.
- Completion defines when storage becomes safe to reuse.
- One notification can describe several completed buffers.
- Hardware status, not interrupt count, proves completion.
- Each shared operation has a documented lock and execution context.
- Stop defines when old buffers become safe to release.

Keep copies, allocation, and user-memory access outside the hard interrupt handler.
Do not assume the playback wait interface is safe in hard interrupt context.

## 11. First playback-state exercise

The first exercise manages capacity reservations only.
It does not store PCM, accept byte writes, or start DMA.
A reservation is permission to use capacity, not a successful audio write.

The exercise tracks:

- Whether the stream accepts reservations, is stopped, or has failed.
- The stream generation.
- Total capacity and reserved frames.
- Writers that wait for capacity.

A fake consumer releases capacity from ordinary kernel execution.
It does not need real interrupts.
The exercise does not claim to implement startup timing, close cancellation, or user-copy safety.

Every reservation call must have an owner that awaits its result.
Dropping a `sync` result does not cancel the coroutine.
The playback object must outlive all outstanding calls, including calls already in the ready queue.

Stop cancels waits but does not prove hardware safety.
Rearm may discard old reservations only after the coordinator safely retires the old stream.
Late releases from the old generation must not change the new generation.

## 12. Acceptance checks

| Case | Required result |
|---|---|
| Write seven bytes | `EINVAL`, with no accepted data |
| Write one frame | Accept complete data and honor the short-stream startup deadline |
| Fill the queue, then write more | Suspend the writer |
| Reclaim capacity | Wake the writer so it can recheck |
| Stop with a blocked writer | Return progress or `EPIPE` |
| Fail with a blocked writer | Return progress or `ENODEV` |
| Rearm before an old writer resumes | Reject the old writer's submission |
| Receive an old completion after rearm | Leave the new stream unchanged |
| Close the final descriptor during a blocked write | Cancel the stream without relying on object destruction |

## 13. Later work

This document defines behavior, not a finished binary interface.
Define control request numbers and fixed-width query structures before exposing controls to userspace.
The current kernel still needs `EBUSY`, `ENOTTY`, and the audio control dispatch.
Return `ENOTTY` for an unknown audio control.
Reject unsupported nonblocking operation and direct DMA mapping.

Do not add recording, multiple clients, or an audio server to this first milestone.
