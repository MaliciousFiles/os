#include "net/netif.h"

#include "async/async.h"

namespace Net {

namespace {

Atomic<uint64_t> cur_gen = 0;
NetIf *registered = nullptr; // constant-initialized: safe from any static initializer

// Delivers on the event loop, after transmit returned
async<void> deliver_later(UniqueRef<Packet> packet, NetIf *netif) {
  packet->netif = netif;
  ip_input(packet, *netif);
  co_return;
}

class Loopback final : public NetIf {
public:
  Loopback() : NetIf("lo", IPV4_LOOPBACK, ipv4(255, 0, 0, 0), 1500) { register_netif(this); }

  bool is_loopback() const override { return true; }

  void transmit(UniqueRef<Packet> packet, Ipv4Addr) override { deliver_later(packet, this); }
};

Loopback lo;

} // namespace

void register_netif(NetIf *netif) {
  NetIf *head = __atomic_load_n(&registered, __ATOMIC_ACQUIRE);
  do {
    netif->next_registered = head;
  } while (!__atomic_compare_exchange_n(&registered, &head, netif, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
  cur_gen.fetch_add(1);
}

void remove_netif(NetIf *netif) {
  NetIf **pp = &registered;
  while (true) {
    NetIf *cur = __atomic_load_n(pp, __ATOMIC_ACQUIRE);
    if (!cur) return;

    if (cur == netif) {
      NetIf *next = __atomic_load_n(&cur->next_registered, __ATOMIC_RELAXED);
      if (__atomic_compare_exchange_n(pp, &cur, next, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        cur_gen.fetch_add(1);
        return;
      }
      // CAS failed (e.g., concurrent register_netif prepended at head); restart from head
      pp = &registered;
      continue;
    }
    pp = &cur->next_registered;
  }
}

uint64_t netif_gen() { return cur_gen.get(); }

NetIf *netifs() { return __atomic_load_n(&registered, __ATOMIC_ACQUIRE); }

NetIf &loopback() { return lo; }

} // namespace Net
