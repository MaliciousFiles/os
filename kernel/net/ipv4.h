#pragma once

#include <cstdint>

#include "lib/shared.h"
#include "net/packet.h"

namespace Net {

// Host byte order
using Ipv4Addr = uint32_t;

constexpr Ipv4Addr ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
  return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(c) << 8) | d;
}

constexpr Ipv4Addr IPV4_ANY = 0;
constexpr Ipv4Addr IPV4_BROADCAST = 0xFFFFFFFF;
constexpr Ipv4Addr IPV4_LOOPBACK = ipv4(127, 0, 0, 1);

constexpr bool is_loopback(Ipv4Addr a) { return (a >> 24) == 127; }
constexpr bool is_multicast(Ipv4Addr a) { return (a >> 28) == 0xE; } // 224.0.0.0/4

constexpr uint8_t PROTO_ICMP = 1;
constexpr uint8_t PROTO_TCP = 6;
constexpr uint8_t PROTO_UDP = 17;

// Multibyte fields are network-order
struct [[gnu::packed]] Ipv4Header {
  uint8_t version_ihl;     // High nibble version, low nibble words
  uint8_t tos;
  uint16_t total_length;   // Header and payload
  uint16_t id;
  uint16_t flags_fragment; // Offset in 8-byte units
  uint8_t ttl;
  uint8_t protocol;
  uint16_t checksum;
  uint32_t src;
  uint32_t dst;
};
static_assert(sizeof(Ipv4Header) == 20);

struct Ipv4Info {
  Ipv4Addr src;
  Ipv4Addr dst;
  uint8_t protocol;
  uint8_t ttl;
  NetIf *netif;
};

// Event-loop delivery, never inside ip_output
using ProtocolHandler = void (*)(UniqueRef<Packet> packet, const Ipv4Info &info);

void register_protocol(uint8_t protocol, ProtocolHandler handler);

struct RegisterProtocol {
  RegisterProtocol(uint8_t protocol, ProtocolHandler handler) { register_protocol(protocol, handler); }
};

struct Route {
  NetIf *netif; // Null when unroutable
  Ipv4Addr next_hop;
  Ipv4Addr src;
  uint64_t netif_gen;
};
Route route(Ipv4Addr dst);

// Transport header first, zero src selects interface.
// Resolve source before computing transport checksum.
int64_t ip_output(UniqueRef<Packet> packet, const Route &r, Ipv4Addr src, Ipv4Addr dst, uint8_t protocol, uint8_t ttl = 64,
                  uint8_t tos = 0, const uint8_t *options = nullptr, uint8_t options_len = 0);

// Packet starts at IPv4 header
void ip_input(UniqueRef<Packet> packet, NetIf &netif);

// RFC 1071, finish returns network-order checksum
uint32_t checksum_add(const void *data, uint32_t len, uint32_t sum = 0);
uint16_t checksum_finish(uint32_t sum);

uint32_t pseudo_header_sum(Ipv4Addr src, Ipv4Addr dst, uint8_t protocol, uint16_t length);

} // namespace Net
