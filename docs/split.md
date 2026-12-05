
I think your proposed division of work is reasonable, but I would make one important adjustment: keep hardware interrupt handling with the audio driver, and give the other person responsibility for the userspace audio interface and interrupt-driven blocking/wakeup behavior.

Your split is:

Person 1: OpenAL Soft backend + interrupt-driven completion.

Person 2: AC'97 audio driver + DMA layer.

The main advantage is that both people can work in parallel on substantial parts of the project. The main disadvantage is that interrupt-driven completion is tightly coupled to the DMA implementation and AC'97 driver.

1. Evaluating the proposed split
Component

Difficulty

Dependencies

OpenAL Soft backend

Medium–High

Userspace audio interface

Interrupt-driven completion

Medium

Driver, DMA buffers, scheduler

AC'97 driver

High

PCI, port I/O, DMA

DMA layer

Medium–High

Physical memory management

The first proposal identifies PCI I/O support, DMA, initial sound playback, interrupts, and userspace exposure as the five milestones.

The second proposal adds the OpenAL Soft backend, which handles opening the audio endpoint, submitting PCM samples, waiting for availability, and controlling playback.

Those are complementary responsibilities, but the key issue is where interrupt-driven completion belongs.

In AC'97, the hardware interrupt signals events related to the DMA buffer descriptors. Processing those events typically involves reading device status, acknowledging interrupts, tracking consumed buffers, and making buffers available for reuse.

That means whoever implements interrupt-driven completion needs to understand the driver's internal DMA buffer management.

You can split these responsibilities, but it introduces coordination between two people modifying closely related driver code.

2. How I would divide the work
I would use this slightly modified arrangement:

Person 1 — Userspace audio and playback interface

Higher-level software

Implement the custom OpenAL Soft backend.

Implement the /dev/audio interface and userspace writes.

Implement blocking writes and waiting for available buffer space.

Handle waking blocked writers when the driver reports a completed buffer.

Test continuous playback from userspace.

Person 2 — AC'97 driver and hardware management

Lower-level kernel software

Extend PCI discovery and I/O BAR support.

Implement port I/O and AC'97 initialization.

Implement the DMA allocation interface and buffer descriptor ring.

Implement the hardware interrupt handler.

Track DMA progress, reclaim completed buffers, and notify the upper layer.

Why I prefer this division
The interrupt handler and DMA layer will naturally share data structures.

AC'97 uses a buffer descriptor list containing addresses of DMA buffers. The device tracks the current descriptor and supports interrupts when buffers complete. 

OSDev Wiki
+1

Consider what happens when a buffer finishes playing:

AC'97 hardware

Finishes playing a DMA buffer

Person 2: Interrupt handler

Acknowledge interrupt, update DMA state, notify available space

Person 1: Kernel playback interface

Wake blocked writers and allow new PCM data to be submitted

OpenAL Soft backend

Continues submitting Minecraft's mixed audio

This also ensures the interrupt handler does not need to perform substantial work or copy userspace buffers directly. It can update the device state and wake the appropriate thread.

3. How much can they work independently?
This is the other major consideration.

With your original division, Person 1 can develop the OpenAL backend independently, but cannot meaningfully implement the actual AC'97 completion handler until Person 2 has established the DMA buffer structures.

With my proposed division, both people can make progress from the beginning.

Stage

Person 1

Person 2

1

Define PCM playback interface

PCI and AC'97 discovery

2

OpenAL backend with mocked audio endpoint

DMA initialization

3

/dev/audio writing and blocking behavior

First sound using a generated tone

4

Integrate wait/wakeup notifications

Interrupt-driven DMA completion

5

Test Minecraft audio

Debug underruns and continuous playback

The key is to establish a common interface early.

Your first proposal already specifies a useful fixed format: 48 kHz, 16-bit signed little-endian stereo PCM. I would retain that restriction and avoid adding format negotiation unless necessary.

For example, you can agree that /dev/audio accepts this PCM format, uses a single playback stream, and either blocks or returns a partial write when insufficient buffer space is available.

At this format, a 20 ms chunk of audio is only 3,840 bytes, making it convenient to test the buffer queue with synthetic PCM before Minecraft or OpenAL Soft is fully integrated.

4. Is the workload balanced?
This is where your original idea has a potential advantage.

The AC'97 driver and DMA implementation may be the most difficult part of the project, particularly if your kernel lacks convenient DMA allocation and PCI interrupt abstractions.

But integrating an actual OpenAL Soft backend into your userspace environment could also become substantial work. It depends on how much of OpenAL Soft and its required runtime functionality you already support.

I would estimate the responsibilities qualitatively as follows:

Area

Estimated effort

OpenAL Soft integration

Medium–High

/dev/audio, blocking and wakeup

Medium

PCI and AC'97 initialization

Medium

DMA infrastructure and buffer queue

High

Hardware interrupts and completion

Medium

So the revised division may leave Person 2 with somewhat more low-level debugging, but I suspect it produces less duplicated effort and fewer merge conflicts.

One way to improve the balance is to have Person 1 help implement or test the generic kernel waiting/wakeup primitives, while Person 2 focuses on hardware-specific interrupts.

5. Could your original split still work?
Yes. If you specifically want Person 1 to work on interrupts, I would establish a strict boundary.

Person 2 would implement the DMA ring, device registers, buffer tracking, and a small interface for reading or updating playback state. Person 1 would implement interrupt registration, handling completion events, and waking blocked writers.

However, both would need to coordinate on device locking, descriptor ownership, and how the interrupt handler acknowledges the hardware.

That is entirely feasible for a two-person team, especially if you want both people to gain kernel-level experience. It just requires more joint development than a clean userspace/kernel split.

My recommendation
I would choose Person 1: OpenAL Soft + userspace audio interface + blocking/wakeup, and Person 2: AC'97 driver + DMA + hardware interrupts.

The one thing I would prioritize before either person starts implementing is an agreement on the interface between the two halves. Otherwise, you risk reaching the end with a functional AC'97 driver and a functional OpenAL backend that cannot communicate properly.

This arrangement follows the architecture of your two proposals, supports parallel development, and makes it easier to test each component independently before introducing Minecraft.

If you want, I can:

Explain coordination challenges between the two persons
Outline testing strategy for the divided components
Suggest modifications to workload balance if needed
