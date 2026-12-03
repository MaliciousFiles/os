#pragma once

#include <cstdint>

namespace Net {

constexpr uint16_t hton16(uint16_t v) { return __builtin_bswap16(v); }
constexpr uint16_t ntoh16(uint16_t v) { return __builtin_bswap16(v); }
constexpr uint32_t hton32(uint32_t v) { return __builtin_bswap32(v); }
constexpr uint32_t ntoh32(uint32_t v) { return __builtin_bswap32(v); }

} // namespace Net
