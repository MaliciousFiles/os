#pragma once

#include <cstdint>
#include "memory/physmem.h"

namespace IOAPIC {
    
    void init(PA physicalBase, uint32_t firstGsi);
    
    void routePciMasked(uint32_t gsi, uint8_t vector, uint32_t destinationApicId);

    void setMasked(uint32_t gsi, bool masked);
    uint64_t readRedirection(uint32_t gsi);



} // namespace IOAPIC
