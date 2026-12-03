#pragma once

#include <cstdint>
#include "async/atomic.h"

void random_seed(uint64_t seed);
uint64_t random();