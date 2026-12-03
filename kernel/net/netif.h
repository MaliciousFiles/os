#pragma once

#include <cstdint>

#include "lib/shared.h"
#include "net/ipv4.h"
#include "net/packet.h"

namespace Net {

class NetIf {
public:
  const char *const name;
  Ipv4Addr addr;
  Ipv4Addr netmask;
  Ipv4Addr gateway = 0; // Zero means no default route
  uint32_t mtu;         // Includes IPv4 header

  NetIf(const char *name, Ipv4Addr addr, Ipv4Addr netmask, uint32_t mtu)
      : name(name), addr(addr), netmask(netmask), mtu(mtu) {}
  virtual ~NetIf() = default;
  NetIf(const NetIf &) = delete;
  NetIf &operator=(const NetIf &) = delete;

  virtual bool is_loopback() const { return false; }

  // IPv4 header first, length <= mtu.
  // Never block or call ip_input synchronously.
  virtual void transmit(UniqueRef<Packet> packet, Ipv4Addr next_hop) = 0;

  // First join or last leave.
  // UDP lock held, must not block.
  virtual void multicast_changed(Ipv4Addr group, bool joined) {
    (void)group;
    (void)joined;
  }

  bool on_link(Ipv4Addr a) const { return (a & netmask) == (addr & netmask); }

  NetIf *next_registered = nullptr;
};

// Registration is permanent
void register_netif(NetIf *netif);

uint64_t netif_gen();

// Append-only list allows lock-free traversal
NetIf *netifs();

NetIf &loopback();

} // namespace Net
