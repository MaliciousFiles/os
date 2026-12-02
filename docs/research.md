Group number: 10


(1) What will you do? (1-2 paragraphs)


Make an audio driver for the kernel. Specifically, the AC’97 playback driver for QEMU. We will support one playback stream, 48 kHz, signed 16 bit little endian stereo. To implement the audio driver, we will first need to modify the device discovery and configuration to the PCI, adding the I/O BAR support. We will also need to edit the Port I/O to enable data transfer for the device. We will also need to add direct memory access buffers for the audio driver, so it can read data from the kernel. We will also need to enable device interrupts, so our audio driver will receive the audio in a timely manner. We will finally need to implement the userspace I/O to allow the user to interact with the audio driver.
To integrate our project under the Minecraft umbrella, we will have to also implement continuous playback and expose playback through a file, probably /dev/audio, allowing programs to submit data to be played. Decoding the sound files, mixing effects, and controlling volume will be done in the user program for Minecraft.




(2) List the milestones of your project in the order you plan to complete them (steps to finishing the project).
 
Extend PCI and Port access
Implement the direct memory access (DMA) layer
Produce the first sound (not implementing interrupts)
Add interrupt-driven completion
Expose playback to userspace


(3) Will you be integrating your work with other teams? If so, how?
 Yes, our work will be integrated with the other projects under the Minecraft umbrella. We will be working under a shared GitHub repository with the end goal of a kernel that can run Minecraft.
(5) What research did you do? Links to articles, papers, etc.
https://docs.kernel.org/core-api/dma-api-howto.html
https://www.qemu.org/docs/master/system/invocation.html#audio-options
https://openal-soft.org/

Enable sound/audio for Minecraft. This includes creating a kernel audio driver and a custom OpenAL Soft backend. The way that sound works in Minecraft is the following:
1. Minecraft decides what sounds to play
2. OpenAL Soft mixes the sound into combined output streams (left and right samples)
3. User calls our backend to send requests to the kernel with streams to play audio
4. Kernel accepts and copies user data into a buffer, gives audio device data, and then monitors how much has been consumed and accepts further data as necessary
We need to create an interface (the OpenAL Soft backend) that allows the user to pass in finalized samples and controls requests to the kernel and the kernel code that communicates to the driver. QEMU has an AC97 (older) or HDA (more modern) virtual sound card that we can interface with.


Audio formatting:


OpenAL Soft Backend (high level):
Inputs: Finished PCM samples, playback commands, output settings (like channel count and format)
Functions: open (kernel audio endpoint), configure settings, start (audio worker), transfer (samples to kernel), wait (for kernel availability to accept more data), stop (/ cancel blocked work), report status
Audio driver (high level):
Inputs: PCM frame writes from user space, request type (open, stop, reset, playback), info about buffer consumption
Functions: initialize audio device, monitor buffer progress/capacity/filling/clean-up, and report status (accepted bytes, errors)
