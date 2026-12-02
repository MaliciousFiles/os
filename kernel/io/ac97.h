#pragma once

#include <cstdint>
#include "io/pci.h"
#include "memory/vmm.h"
#include "async/mutex.h"

struct BufferDescriptor {
    uint32_t address;
    uint16_t sampleCount;
    uint16_t flags;
};
static_assert(sizeof(BufferDescriptor) == 8);


struct DMARegion {
    VA virtualAddress;
    PA dmaAddress;
    size_t size;

    DMARegion(VA va, PA pa, size_t size) : virtualAddress(va), dmaAddress(pa), size(size) {}
    DMARegion(const DMARegion&) = delete;
    DMARegion& operator=(const DMARegion&) = delete;
};

static constexpr unsigned SLOT_COUNT = 32;
static constexpr unsigned QUEUE_CAPACITY = SLOT_COUNT - 1;

class AC97Driver {
private:
    std::optional<PCI::Function> device;
    uint16_t mixerBase = 0;
    uint16_t busMasterBase = 0;

    StrongRef<DMARegion> descriptorList;
    StrongRef<DMARegion> audioPages[SLOT_COUNT];
    BufferDescriptor* bdl = nullptr;
    uint32_t bdlDMAAddress = 0;

    unsigned head = 0;
    unsigned tail = 0;
    unsigned queued = 0;
    bool started = false;
    bool initialized = false;
    bool stopping = false;
    bool failed = false;
    bool registersReady = false;
    bool safelyStopped = false;


    BlockingLock lifecycleLock{};
    SpinLock queueLock{};
    uint64_t irqCount = 0;
    uint64_t completionCount = 0;
    uint64_t fifoErrors = 0;

    uint8_t read8(uint16_t offset) const { return inb(busMasterBase + offset); }
    uint16_t read16(uint16_t offset) const { return inw(busMasterBase + offset); }
    uint16_t readMixer16(uint16_t offset) const { return inw(mixerBase + offset); }
    uint32_t read32(uint16_t offset) const { return inl(busMasterBase + offset); }
    void write8(uint16_t offset, uint8_t value) { outb(busMasterBase + offset, value); }
    void write16(uint16_t offset, uint16_t value) { outw(busMasterBase + offset, value); }
    void writeMixer16(uint16_t offset, uint16_t value) { outw(mixerBase + offset, value); }
    void write32(uint16_t offset, uint32_t value) { outl(busMasterBase + offset, value); }

    bool acquireCodec();
    bool writeCodec16(uint16_t offset, uint16_t value);
    bool initializeCodec();
    void allocatePlaybackMemory();


    sync<bool> haltPcmOutput();
    sync<bool> resetPcmOutput();
    sync<bool> waitForQueue(bool empty);
    void failLocked();
    void reclaimCompletedLocked();

public:
    AC97Driver();
    AC97Driver(const AC97Driver&) = delete;
    AC97Driver& operator=(const AC97Driver&) = delete;

    ~AC97Driver();

    sync<bool> initialize();
    sync<bool> stopPlayback();
    sync<bool> submitAudio(const int16_t* interleaved, size_t frameCount);
    sync<bool> drainDMA();

    bool usable();
    uint64_t interrupt_count();
    uint64_t completion_count();
    bool handleInterrupt();
};
