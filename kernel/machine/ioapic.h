#pragma once

#include <cstdint>
#include "memory/physmem.h"

namespace IOAPIC {

    // QEMU q35's I/O APIC, initialized once by kernel_main
    constexpr uint64_t Q35_BASE = 0xFEC00000;

    // Device IRQ vectors. Taken elsewhere: 0 and 6 (#DE, #UD), 13, 14
    // (#GP, #PF), 50 (spurious), 51 (TLB), 52 (kill), 53 (timer).
    constexpr uint8_t AC97_VECTOR = 0x40;
    constexpr uint8_t PS2_VECTOR = 0x41;

    void init(PA physicalBase, uint32_t firstGsi);

    void routePciMasked(uint32_t gsi, uint8_t vector, uint32_t destinationApicId);

    // ISA IRQs (identity GSIs, no overrides): edge-triggered, active-high
    void routeIsa(uint32_t gsi, uint8_t vector, uint32_t destinationApicId, bool masked);

    void setMasked(uint32_t gsi, bool masked);
    uint64_t readRedirection(uint32_t gsi);



}
