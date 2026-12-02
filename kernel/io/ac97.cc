#include "io/ac97.h"
#include "kernel_main.h"
#include "machine/x86_64.h"

#include "machine/ioapic.h"
#include "structures/ccb.h"
#include "structures/pcb.h"

namespace {

    constexpr uint16_t BD_IOC = 1u << 15;

    constexpr uint16_t PO_BDBAR = 0x10;
    constexpr uint16_t PO_CIV   = 0x14;
    constexpr uint16_t PO_LVI   = 0x15;
    constexpr uint16_t PO_SR    = 0x16;
    constexpr uint16_t PO_CR    = 0x1B;

    constexpr uint8_t CR_RUN    = 1u;
    constexpr uint8_t CR_RESET  = 1u << 1;
    constexpr uint8_t CR_IOCE   = 1u << 4;
    constexpr uint8_t CR_FEIE   = 1u << 3;
    constexpr uint8_t CR_LVBIE  = 1u << 2;

    constexpr uint16_t SR_HALTED = 1u;
    constexpr uint16_t SR_CELV   = 1u << 1;
    constexpr uint16_t SR_ACK    = 0x001C;
    constexpr uint16_t SR_FIFO_ERROR = 1u << 4;
    constexpr uint16_t PO_PICB = 0x18;

    constexpr uint16_t BD_ZERO_ON_UNDERRUN = 0;
    constexpr uint8_t PCM_RUNNING = CR_RUN | CR_IOCE | CR_FEIE | CR_LVBIE;

    template <typename Predicate>
    bool waitFor(Predicate ready, uint64_t timeoutMs = 100) {
        const uint64_t start = rdtsc();
        const uint64_t timeoutTicks = (Sys::tsc_hz / 1000) * timeoutMs;

        while (!ready()) {
            if (rdtsc() - start >= timeoutTicks) {
                return false;
            }
            pause();
        }

        return true;
    }

}



StrongRef<DMARegion> allocateDMA32Page() {
    const PPN frame = physMem.allocBelow4G();
    const PA physical{frame};

    ASSERT(physical.pa() % FRAME_SIZE == 0);
    ASSERT(physical.pa() <= (UINT64_C(1) << 32) - FRAME_SIZE);

    return StrongRef<DMARegion>::make(VA{physical}, physical, FRAME_SIZE);

}


constexpr uint16_t AC97_VENDOR_ID = 0x8086;
constexpr uint16_t AC97_DEVICE_ID = 0x2415;
constexpr uint32_t PCI_COMMAND = 0x4;

AC97Driver::AC97Driver() : device(PCI::find(AC97_VENDOR_ID, AC97_DEVICE_ID)) {}

AC97Driver::~AC97Driver() {
    // This is a global device, not a per-open object. Never destroy a live
    // interrupt target, even though its DMA frames are deliberately pinned.
    ASSERT(!registersReady || (!initialized && safelyStopped));
}

bool AC97Driver::usable() {
    LockGuard guard{queueLock};
    return device.has_value() && !failed && (initialized || safelyStopped);
}

uint64_t AC97Driver::interrupt_count() {
    LockGuard guard{queueLock};
    return irqCount;
}

uint64_t AC97Driver::completion_count() {
    LockGuard guard{queueLock};
    return completionCount;
}

sync<bool> AC97Driver::initialize() {
    auto lifecycle = co_await lifecycleLock;
    {
        LockGuard guard{queueLock};
        if (!device || failed) co_return false;
        if (initialized) co_return true;
    }

    // Only lifecycle operations change registersReady. Do not reprobe BARs
    // or rewrite port bases once IRQs can be in flight on another CPU.
    if (!registersReady) {
        // io_bar() asserts for non-I/O BARs, so reject them first.
        if ((device->read(0x10) & 1u) == 0 || (device->read(0x14) & 1u) == 0) {
            co_return false;
        }
        auto mixer = device->io_bar(0);
        auto busMaster = device->io_bar(1);
        if (mixer.size < 0x100 || busMaster.size < 0x40) co_return false;

        constexpr uint32_t COMMAND_IO = 1u;
        constexpr uint32_t COMMAND_BUS_MASTER = 1u << 2;
        uint32_t command = device->read(PCI_COMMAND) & 0xFFFFu;
        command &= ~(1u << 10);
        device->write(PCI_COMMAND, command | COMMAND_IO | COMMAND_BUS_MASTER);

        // Board-specific routing, NOT general PCI INTx discovery: q35 with
        // -device AC97,addr=0x5 uses INTA -> GSI 21, IDT vector 0x40.
        IOAPIC::routePciMasked(21, 0x40, impl::CCB::current()->apic_id);
        LockGuard guard{queueLock};
        mixerBase = mixer.port;
        busMasterBase = busMaster.port;
        registersReady = true;
    }

    if (!(co_await resetPcmOutput())) co_return false;
    if (!initializeCodec()) {
        LockGuard guard{queueLock};
        failLocked();
        co_return false;
    }

    {
        LockGuard guard{queueLock};
        // IRQs can still be in flight despite masking. Publish/reset all
        // software state under the same lock as the handler, after halt.
        if (failed) co_return false;
        allocatePlaybackMemory();
        write16(PO_SR, SR_ACK);
        stopping = false;
        initialized = true;
    }

    IOAPIC::setMasked(21, false);
    co_return true;

}

void AC97Driver::allocatePlaybackMemory() {

    if (descriptorList == nullptr) {
        descriptorList = allocateDMA32Page();
    }

    bdl = descriptorList->virtualAddress;
    bdlDMAAddress = uint32_t(descriptorList->dmaAddress.pa());


    for (unsigned i = 0; i < SLOT_COUNT; i++) {
        if (audioPages[i] == nullptr) {
            audioPages[i] = allocateDMA32Page();
        }

        bdl[i] = BufferDescriptor{
            uint32_t(audioPages[i]->dmaAddress.pa()),
            0,
            BD_ZERO_ON_UNDERRUN
        };
    }

    head = 0;
    tail = 0;
    queued = 0;
    started = false;

    mem_release();
    write32(PO_BDBAR, bdlDMAAddress);

}

sync<bool> AC97Driver::resetPcmOutput() {
    if (!(co_await haltPcmOutput())) co_return false;

    write8(PO_CR, CR_RESET);
    if (!waitFor([this] { return (read8(PO_CR) & CR_RESET) == 0; })) {
        LockGuard guard{queueLock};
        failLocked();
        co_return false;
    }
    write16(PO_SR, SR_ACK);
    co_return true;
}

void AC97Driver::failLocked() {
    failed = true; // Permanent: initialize() must never republish these pages.
    initialized = false;
    stopping = true;
    if (registersReady) write8(PO_CR, 0);
}

sync<bool> AC97Driver::haltPcmOutput() {
    {
        LockGuard guard{queueLock};
        if (!registersReady) co_return true;
        initialized = false;
        stopping = true; // Explicit halt is NOT final-descriptor completion.
        write8(PO_CR, 0);
    }
    IOAPIC::setMasked(21, true);

    const uint64_t deadline = rdtsc() + Sys::tsc_hz / 10;
    for (;;) {
        {
            LockGuard guard{queueLock};
            if (read16(PO_SR) & SR_HALTED) {
                write16(PO_SR, SR_ACK);
                started = false;
                safelyStopped = true;
                head = tail = queued = 0; // Only after DMA is known halted.
                co_return true;
            }
            if (rdtsc() >= deadline) {
                safelyStopped = false;
                failLocked();
                co_return false;
            }
        }
        co_await impl::sleep_until(rdtsc() + Sys::tsc_hz / 1000);
    }
}

sync<bool> AC97Driver::stopPlayback() {
    auto lifecycle = co_await lifecycleLock;
    co_return co_await haltPcmOutput();
}

void AC97Driver::reclaimCompletedLocked() {

    if (!initialized || stopping || failed || !started || queued == 0) {
        return;
    }

    const uint32_t snapshot = read32(PO_CIV);
    const unsigned civ = snapshot & 31u;
    const uint16_t status = uint16_t(snapshot >> 16);
    // Polling must detect FIFO errors too, including when an IRQ was lost.
    if (status & SR_FIFO_ERROR) {
        fifoErrors++;
        failLocked();
        return;
    }

    unsigned finished = (civ + SLOT_COUNT - head) % SLOT_COUNT;

    if (finished >= queued) {
        return;
    }

    const unsigned lastPublished = (tail + SLOT_COUNT - 1) % SLOT_COUNT;

    const uint16_t endState = SR_HALTED | SR_CELV;

    if ((status & endState) == endState && civ == lastPublished
        && read16(PO_PICB) == 0) {
        finished++;
    }

    head = (head + finished) % SLOT_COUNT;
    queued -= finished;
    completionCount += finished;

}

bool AC97Driver::handleInterrupt() {
    LockGuard guard{queueLock};

    if (!registersReady) return false;
    const uint16_t pending = read16(PO_SR) & SR_ACK;
    if (pending == 0) {
        return false;
    }

    write16(PO_SR, pending);

    irqCount++;

    if (pending & SR_FIFO_ERROR) {
        fifoErrors++;
        failLocked();
    } else {
        reclaimCompletedLocked();
    }
    // Queue waiters use bounded sleeping polls; failure is visible on their
    // next poll (at most one scheduler tick), without an IRQ-only wakeup race.
    return true;
}

sync<bool> AC97Driver::submitAudio(const int16_t* interleaved, size_t frameCount) {
    constexpr size_t channels = 2;

    constexpr size_t maxFrames = FRAME_SIZE / (channels * sizeof(int16_t));

    if (interleaved == nullptr
        || frameCount == 0 || frameCount > maxFrames) {

        co_return false;
    }

    auto lifecycle = co_await lifecycleLock;
    if (!(co_await waitForQueue(false))) co_return false;
    LockGuard guard{queueLock};

    if (!initialized || failed || stopping) {
        co_return false;
    }

    const unsigned slot = tail;
    const size_t sampleCount = frameCount * channels;

    int16_t* destination = audioPages[slot]->virtualAddress;

    memcpy(destination, interleaved, sampleCount * sizeof(int16_t));

    bdl[slot].sampleCount = uint16_t(sampleCount);
    bdl[slot].flags = BD_ZERO_ON_UNDERRUN | BD_IOC;

    mem_release();


    tail = (tail + 1) % SLOT_COUNT;
    queued++;

    write8(PO_LVI, uint8_t(slot));

    if (!started) {
        safelyStopped = false;
        write8(PO_CR, PCM_RUNNING);
        started = true;
    }

    co_return true;
}

sync<bool> AC97Driver::waitForQueue(bool empty) {
    // At 48 kHz the entire 31 x 1024-frame ring lasts less than 0.7 s.
    // Two seconds bounds a lost IRQ/device stall without spinning a CPU.
    const uint64_t deadline = rdtsc() + 2 * Sys::tsc_hz;
    for (;;) {
        {
            LockGuard guard{queueLock};
            if (!initialized || failed || stopping) co_return false;
            reclaimCompletedLocked();
            if (failed) co_return false;
            if (empty ? queued == 0 : queued < QUEUE_CAPACITY) co_return true;
            if (rdtsc() >= deadline) {
                failLocked();
                co_return false;
            }
        }
        co_await impl::sleep_until(rdtsc() + Sys::tsc_hz / 1000);
    }
}

sync<bool> AC97Driver::drainDMA() {
    auto lifecycle = co_await lifecycleLock;
    co_return co_await waitForQueue(true);
}

//codec stuff

bool AC97Driver::acquireCodec() {
    return waitFor([this] {
        return (read8(0x34) & 1u) == 0;
    });
}

bool AC97Driver::writeCodec16(uint16_t offset, uint16_t value) {
    if (!acquireCodec()) {
        return false;
    }

    writeMixer16(offset, value);
    return true;
}

bool AC97Driver::initializeCodec() {
    constexpr uint16_t GLOB_CNT = 0x2C;
    constexpr uint16_t GLOB_STA = 0x30;

    constexpr uint32_t COLD_RELEASE = 1u << 1;
    constexpr uint32_t WARM_RESET   = 1u << 2;
    constexpr uint32_t LINK_OFF     = 1u << 3;
    constexpr uint32_t CODEC_READY  = 1u << 8;

    uint32_t control = read32(GLOB_CNT);
    const bool coldResetHeld = (control & COLD_RELEASE) == 0;

    control &= ~(LINK_OFF | WARM_RESET | 1u);
    control |= COLD_RELEASE;

    if (!coldResetHeld && (read32(GLOB_STA) & CODEC_READY) == 0) {
        control |= WARM_RESET;
    }

    write32(GLOB_CNT, control);

    if (!waitFor([this] {
        return (read32(GLOB_STA) & CODEC_READY) != 0;
    }, 1000)) {
        return false;
    }

    if (!writeCodec16(0x00, 0x0000) || !writeCodec16(0x26, 0x0000)) {
        return false;
    }

    if (!waitFor([this] {
        if (!acquireCodec()) {
            return false;
        }

        const uint16_t power = readMixer16(0x26);

        return power != 0xFFFF && (power & 0x000F) == 0x000F;
    }, 1000)) {
        return false;
    }

    if (!writeCodec16(0x2A, 0x0000)) {
        return false;
    }

    return writeCodec16(0x02, 0x0000) && writeCodec16(0x18, 0x0808);

}

//interrupt thingy

extern "C" void ac97Handler() {
    if (impl::ac97 != nullptr) {
        impl::ac97->handleInterrupt();
    }

    Msr::EOI().write(0);
}
