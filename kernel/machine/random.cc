#include "random.h"
#include "machine/machine.h"

namespace {
    Atomic<uint64_t> state{0};
}

void random_seed(uint64_t seed) { state.set(seed); }

bool hardware_random(uint64_t &word) {
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    if (!(c & (1u << 30))) return false;
    for (int attempt = 0; attempt < 10; ++attempt) {
        uint64_t value;
        unsigned char ready;
        asm volatile("rdrand %0; setc %1" : "=&r"(value), "=qm"(ready) : : "cc");
        if (ready) { word = value; return true; }
    }
    return false;
}

uint64_t random() {
    uint64_t word;
    if (hardware_random(word)) return word;
    uint64_t z = state.fetch_add(0X9e3779b97f4a7c15ULL) + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
