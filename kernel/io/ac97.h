#pragma once

#include <cstdint>
#include "io/pci.h"
#include "memory/vmm.h"
#include "async/event.h"

struct BufferDescriptor {
    uint32_t address;
    uint16_t sampleCount;
    uint16_t flags;
};


//contains information about each region
struct DMARegion {
    VA virtualAddress;
    PA dmaAddress; //will be the physical address? must fit in 32 bits tho
    size_t size;

    DMARegion(VA va, PA pa, size_t size) : virtualAddress(va), dmaAddress(pa), size(size) {}

    DMARegion(const DMARegion&) = delete;
    DMARegion& operator=(const DMARegion&) = delete;

    ~DMARegion() {
        PPN frame = PPN{dmaAddress};
        physMem.free(frame);
    }
};


static constexpr unsigned SLOT_COUNT = 32;
static constexpr unsigned QUEUE_CAPACITY = SLOT_COUNT - 1;


class AC97Driver {
private:
    PCI::Function device;

    uint16_t mixerBase;
    uint16_t busMasterBase;

    StrongRef<DMARegion> descriptorList;
    StrongRef<DMARegion> audioPages[SLOT_COUNT];

    BufferDescriptor* bdl = nullptr;
    uint32_t bdlDMAAddress = 0;;

    unsigned head = 0;
    unsigned tail = 0;
    unsigned queued = 0;

    bool started = false;
    bool initialized = false;


    BlockingLock playbackLock{};

    SpinLock queueLock{};
    Event queueChanged{};

    uint64_t irqCount = 0;
    uint64_t fifoErrors = 0;


    uint8_t read8(uint16_t offset) const {
        return inb(busMasterBase + offset);
    }

    uint16_t read16(uint16_t offset) const {
        return inw(busMasterBase + offset);
    }

    uint16_t readMixer16(uint16_t offset) const {
        return inw(mixerBase + offset);
    }

    uint32_t read32(uint16_t offset) const {
        return inl(busMasterBase + offset);
    }

    void write8(uint16_t offset, uint8_t value) {
        outb(busMasterBase + offset, value);
    }

    void write16(uint16_t offset, uint16_t value) {
        outw(busMasterBase + offset, value);
    }

    void writeMixer16(uint16_t offset, uint16_t value) {
        outw(mixerBase + offset, value);
    }

    void write32(uint16_t offset, uint32_t value) {
        outl(busMasterBase + offset, value);
    }

    uint16_t pcmStatus() const {
        return read16(0x16);
    }

    uint8_t currentPcmDescriptor() const {
        return read8(0x14);
    }

    uint16_t remainingPcmSamples() const {
        return read16(0x18);
    }

    bool acquireCodec();
    bool writeCodec16(uint16_t offset, uint16_t value);
    bool initializeCodec();

    void allocatePlaybackMemory();
    bool resetPcmOutput();

    void reclaimCompletedLocked();

public:

    AC97Driver ();

    bool initialize();


    bool stopPlayback();

    bool handleInterrupt();

    sync<bool> submitAudio(const int16_t* interleaved, size_t frameCount);
    sync<bool> drainDMA();
};