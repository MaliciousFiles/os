#pragma once

#include <cstdint>
#include "async/atomic.h"

void random_seed(uint64_t seed);
// Retry RDRAND when available. False leaves the caller's word unchanged.
bool hardware_random(uint64_t &word);
// Hardware randomness, with the seeded SplitMix64 generator as fallback.
uint64_t random();
