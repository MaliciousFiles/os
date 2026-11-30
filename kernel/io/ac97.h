#pragma once

#include <cstdint>
#include "io/pci.h"

class BufferDescriptor; 


//contains information about each region
struct DMARegion {
    VA virtualAddress;
    PA dmaAddress; //will be the physical address? must fit in 32 bits tho
    size_t size;
};


class AC97Driver {
private:
    PCI::Function device;

    uint16_t mixerBase;
    uint16_t busMasterBase;

    BufferDescriptor* bdl;
    uintptr_t bdlDMAAddress;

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

    AC97Driver ();

public:
    void initialize();
    void startPlayback();
    void stopPlayback();

    void submitAudio();

}