#include "async/atomic.h"

namespace {
    Atomic<uint64_t> state{0};
}

void random_seed(uint64_t seed) { state.set(seed); }

uint64_t random() {
    uint64_t z = state.fetch_add(0X9e3779b97f4a7c15ULL) + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}