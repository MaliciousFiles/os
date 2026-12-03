#include "machine/ioapic.h"
#include "memory/vmm.h"
#include "async/spin_lock.h"
#include "lib/debug.h"

namespace {
    volatile uint32_t* registers = nullptr;

    uint32_t gsiBase = 0;
    uint32_t pinCount = 0;

    SpinLock registerLock{};

    const uint32_t MASKED = 1u << 16;
    const uint32_t LEVEL = 1u << 15;
    const uint32_t ACTIVE_LOW = 1u << 13;

    uint32_t readRegister(uint32_t index) {
        registers[0] = index;
        return registers[4];
    }

    void writeRegister(uint32_t index, uint32_t value) {
        registers[0] = index;
        registers[4] = value;
    }

    uint32_t lowRegister(uint32_t gsi) {
        ASSERT(registers != nullptr);
        ASSERT(gsi >= gsiBase);

        const uint32_t pin = gsi - gsiBase;
        ASSERT(pin < pinCount);

        return 0x10 + 2 * pin;
    }

}

void IOAPIC::init(PA physicalBase, uint32_t firstGsi) {
    LockGuard guard{registerLock};

    ASSERT(registers == nullptr);

    const VA mapping = VMM::map_device(physicalBase, FRAME_SIZE, true);

    registers = (volatile uint32_t*)(mapping.va());

    gsiBase = firstGsi;

    const uint32_t version = readRegister(1);
    ASSERT(version != 0 && version != 0xFFFFFFFFu);

    pinCount = ((version >> 16) & 0xFFu) + 1;

    ASSERT(pinCount <= 120);


}

void IOAPIC::routePciMasked(uint32_t gsi, uint8_t vector, uint32_t destinationApicId) {
    LockGuard guard{registerLock};

    ASSERT(vector >= 0x20 && vector < 0xFF);

    ASSERT(destinationApicId < 0xFF);

    const uint32_t reg = lowRegister(gsi);

    writeRegister(reg, readRegister(reg) | MASKED);
    (void)readRegister(reg);

    writeRegister(reg + 1, destinationApicId << 24);

    writeRegister(reg, uint32_t(vector) | ACTIVE_LOW | LEVEL | MASKED);

    (void)readRegister(reg);
}

void IOAPIC::routeIsa(uint32_t gsi, uint8_t vector, uint32_t destinationApicId, bool masked) {
    LockGuard guard{registerLock};

    ASSERT(vector >= 0x20 && vector < 0xFF);

    ASSERT(destinationApicId < 0xFF);

    const uint32_t reg = lowRegister(gsi);

    writeRegister(reg, readRegister(reg) | MASKED);
    (void)readRegister(reg);

    writeRegister(reg + 1, destinationApicId << 24);

    writeRegister(reg, uint32_t(vector) | (masked ? MASKED : 0));

    (void)readRegister(reg);
}

void IOAPIC::setMasked(uint32_t gsi, bool masked) {
    LockGuard guard{registerLock};

    const uint32_t reg = lowRegister(gsi);
    const uint32_t old = readRegister(reg);

    writeRegister(reg, masked ? (old | MASKED) : (old & ~MASKED));

    (void)readRegister(reg);
}

uint64_t IOAPIC::readRedirection(uint32_t gsi) {
    LockGuard guard{registerLock};

    const uint32_t reg = lowRegister(gsi);
    const uint32_t low = readRegister(reg);
    const uint32_t high = readRegister(reg + 1);

    return uint64_t(low) | (uint64_t(high) << 32);
}
