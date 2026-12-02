/*
 * UDP (RFC 768): AF_INET, SOCK_DGRAM.
 *
 * A UDP socket is an address (IPv4 address + port) and a queue of received
 * datagrams. Sending wraps the bytes in an 8-byte header and hands them to
 * IPv4. Receiving (udp_input) finds the socket bound to the datagram's
 * destination port and queues it there. Datagrams are delivered whole or not
 * at all, with no ordering, retransmission or connection.
 *
 * Multicast (Minecraft's LAN discovery sends to 224.0.2.60:4445): a socket
 * joins a group (IP_ADD_MEMBERSHIP), then any socket bound to the group's
 * port gets the group's datagrams. Sending to a group also delivers a copy
 * on this host (IP_MULTICAST_LOOP, on by default).
 *
 * Locks, in this order: table_lock (every socket's address, connection and
 * memberships, and the list of sockets) -> a socket's own lock (its receive
 * queue) -> its poll queue. Nothing takes table_lock with a socket lock held.
 *
 * Not here yet: ICMP errors (a connected socket hearing "port unreachable"
 * would get ECONNREFUSED), SO_RCVTIMEO, IPv6.
 */

#include "async/event.h"
#include "machine/machine.h"
#include "net/byte_order.h"
#include "net/netif.h"
#include "net/socket.h"
#include "syscall.h"

namespace Net {

namespace {

struct [[gnu::packed]] UdpHeader {
  uint16_t src_port; // big-endian, like the rest
  uint16_t dst_port;
  uint16_t length;   // header + payload
  uint16_t checksum; // 0: none (allowed over IPv4)
};
static_assert(sizeof(UdpHeader) == 8);

constexpr uint16_t EPHEMERAL_FIRST = 32768; // Linux's default range
constexpr uint16_t EPHEMERAL_LAST = 60999;
constexpr uint32_t MAX_GROUPS = 8;          // memberships per socket
constexpr int DEFAULT_RCVBUF = 212992;      // Linux's default
// What a queued datagram counts against the receive buffer: the frame it
// holds, however small it is (so tiny datagrams can't pin unbounded memory)
constexpr uint64_t DATAGRAM_COST = FRAME_SIZE;

// A received datagram waiting in a socket's queue. The packet's data is the
// payload (the headers are stripped).
struct Datagram {
  Datagram *next = nullptr;
  UniqueRef<Packet> packet;
  Ipv4Addr src;
  uint16_t src_port;
};

class UdpSocket;

SpinLock table_lock;
UdpSocket *all_sockets = nullptr; // every UDP socket, bound or not
uint16_t next_ephemeral = EPHEMERAL_FIRST;

UniqueRef<Packet> copy_of(Packet &packet) {
  UniqueRef<Packet> copy{new Packet};
  memcpy(copy->append(packet.length()), packet.data(), packet.length());
  return copy;
}

NetIf *netif_with_addr(Ipv4Addr addr) {
  for (NetIf *n = netifs(); n; n = n->next_registered) {
    if (n->addr == addr) return n;
  }
  return nullptr;
}

class UdpSocket final : public SocketFile {
  // --- under table_lock ---
  UdpSocket *prev_socket = nullptr;
  UdpSocket *next_socket = nullptr;
  bool bound = false;
  bool reuse_addr = false; // SO_REUSEADDR / SO_REUSEPORT as they were at bind
  bool reuse_port = false;
  Ipv4Addr local_addr = IPV4_ANY;
  uint16_t local_port = 0;
  bool connected = false;
  Ipv4Addr peer_addr = 0;
  uint16_t peer_port = 0;
  struct Membership {
    Ipv4Addr group;
    NetIf *netif;
  } groups[MAX_GROUPS];
  uint32_t group_count = 0;

  // --- under lock ---
  SpinLock lock;
  Datagram *head = nullptr;
  Datagram *tail = nullptr;
  uint64_t queued = 0; // DATAGRAM_COST per queued datagram
  Event has_data;
  bool read_shut = false;
  bool write_shut = false;

  // --- IPPROTO_IP options, under options_lock ---
  int ttl = 64;
  int tos = 0;
  int multicast_ttl = 1; // like Linux: multicast stays on the local network
  int multicast_loop = 1;
  Ipv4Addr multicast_if = IPV4_ANY;

public:
  UdpSocket() : SocketFile(AF_INET, SOCK_DGRAM, IPPROTO_UDP) {
    options.rcvbuf = DEFAULT_RCVBUF;
    LockGuard g{table_lock};
    next_socket = all_sockets;
    if (all_sockets) all_sockets->prev_socket = this;
    all_sockets = this;
  }

  // The first thing it does is take table_lock: udp_input, which delivers
  // to sockets while holding it, never sees one half destroyed.
  ~UdpSocket() override {
    {
      LockGuard g{table_lock};
      if (prev_socket) prev_socket->next_socket = next_socket;
      else all_sockets = next_socket;
      if (next_socket) next_socket->prev_socket = prev_socket;
      for (uint32_t i = 0; i < group_count; i++) leave_locked(groups[i]);
    }
    while (head) {
      Datagram *d = head;
      head = d->next;
      delete d;
    }
  }

  static int64_t create(int type, int protocol, StrongRef<impl::OpenFile> &out) {
    if (type != SOCK_DGRAM) return Syscall::EPROTONOSUPPORT;
    if (protocol != 0 && protocol != IPPROTO_UDP) return Syscall::EPROTONOSUPPORT;
    out = StrongRef<impl::OpenFile>{new UdpSocket};
    return 0;
  }

  // ------------------------------------------------------------------
  // Addresses: bind, connect, names
  // ------------------------------------------------------------------

  int64_t bind(const SockAddr &sa) override {
    Ipv4Addr addr;
    uint16_t port;
    if (auto error = to_inet(sa, addr, port)) return error;
    // the address has to be ours (or any, or a group to receive from)
    if (addr != IPV4_ANY && !is_loopback(addr) && !is_multicast(addr) && addr != IPV4_BROADCAST &&
        netif_with_addr(addr) == nullptr)
      return Syscall::EADDRNOTAVAIL;

    bool want_reuse_addr, want_reuse_port;
    {
      LockGuard g{options_lock};
      want_reuse_addr = options.reuse_addr;
      want_reuse_port = options.reuse_port;
    }

    LockGuard g{table_lock};
    if (bound) return Syscall::EINVAL;
    reuse_addr = want_reuse_addr;
    reuse_port = want_reuse_port;
    if (port == 0) {
      port = free_ephemeral_port_locked();
      if (port == 0) return Syscall::EADDRINUSE;
    } else if (conflicts_locked(addr, port)) {
      return Syscall::EADDRINUSE;
    }
    local_addr = addr;
    local_port = port;
    bound = true;
    return 0;
  }

  // Sets the default destination (and only accepts datagrams from it).
  // AF_UNSPEC undoes that.
  sync<int64_t> connect(const SockAddr &sa, bool) override {
    if (sa.family() == AF_UNSPEC) {
      LockGuard g{table_lock};
      connected = false;
      co_return 0;
    }
    Ipv4Addr addr;
    uint16_t port;
    if (auto error = to_inet(sa, addr, port)) co_return error;
    if (port == 0) co_return Syscall::EINVAL;
    Route r = route(addr);
    if (r.netif == nullptr) co_return Syscall::ENETUNREACH;

    LockGuard g{table_lock};
    if (!bound) {
      if (auto error = autobind_locked()) co_return error;
    }
    // like Linux: the socket now has a definite source address
    if (local_addr == IPV4_ANY) local_addr = r.src;
    connected = true;
    peer_addr = addr;
    peer_port = port;
    co_return 0;
  }

  int64_t getsockname(SockAddr &out) override {
    LockGuard g{table_lock};
    out = from_inet(local_addr, local_port);
    return 0;
  }

  int64_t getpeername(SockAddr &out) override {
    LockGuard g{table_lock};
    if (!connected) return Syscall::ENOTCONN;
    out = from_inet(peer_addr, peer_port);
    return 0;
  }

  int64_t shutdown(int how) override {
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return Syscall::EINVAL;
    {
      LockGuard g{table_lock};
      if (!connected) return Syscall::ENOTCONN; // like Linux
    }
    LockGuard g{lock};
    if (how != SHUT_WR) read_shut = true;
    if (how != SHUT_RD) write_shut = true;
    has_data.trigger();
    poll_queue.notify(mask_locked());
    return 0;
  }

  // ------------------------------------------------------------------
  // Sending
  // ------------------------------------------------------------------

  sync<int64_t> sendto(const IoBuffer &data, uint64_t len, int, const SockAddr *dest) override {
    if (len + sizeof(UdpHeader) > Packet::MAX_PAYLOAD) co_return Syscall::EMSGSIZE;
    {
      LockGuard g{lock};
      if (write_shut) co_return Syscall::EPIPE;
    }

    Ipv4Addr dst = IPV4_ANY;
    uint16_t dst_port = 0;
    if (dest) {
      if (auto error = to_inet(*dest, dst, dst_port)) co_return error;
      if (dst_port == 0) co_return Syscall::EINVAL;
    }

    int send_ttl, send_mc_ttl, loop, broadcast;
    Ipv4Addr mc_if;
    {
      LockGuard g{options_lock};
      send_ttl = ttl;
      send_mc_ttl = multicast_ttl;
      loop = multicast_loop;
      mc_if = multicast_if;
      broadcast = options.broadcast;
    }

    Ipv4Addr src;
    uint16_t src_port;
    {
      LockGuard g{table_lock};
      if (!dest) {
        if (!connected) co_return Syscall::EDESTADDRREQ;
        dst = peer_addr;
        dst_port = peer_port;
      }
      if (!bound) {
        if (auto error = autobind_locked()) co_return error;
      }
      src = is_multicast(local_addr) ? IPV4_ANY : local_addr; // a group isn't a source
      src_port = local_port;
    }

    if (dst == IPV4_BROADCAST && !broadcast) co_return Syscall::EACCES; // like Linux: needs SO_BROADCAST

    // Pick the interface and source address now: the checksum covers them
    NetIf *via = nullptr;
    if (is_multicast(dst) && mc_if != IPV4_ANY) {
      via = netif_with_addr(mc_if);
      if (via == nullptr) co_return Syscall::EADDRNOTAVAIL;
    }
    Route r = via ? Route{via, dst, via->addr} : route(dst);
    if (r.netif == nullptr) co_return Syscall::ENETUNREACH;
    if (src == IPV4_ANY) src = r.src;

    UniqueRef<Packet> packet{new Packet};
    data.read(0, packet->append(uint32_t(len)), len);
    auto *h = (UdpHeader *)packet->prepend(sizeof(UdpHeader));
    uint16_t length = uint16_t(packet->length());
    h->src_port = hton16(src_port);
    h->dst_port = hton16(dst_port);
    h->length = hton16(length);
    h->checksum = 0;
    uint16_t sum = checksum_finish(checksum_add(packet->data(), length, pseudo_header_sum(src, dst, PROTO_UDP, length)));
    h->checksum = sum ? sum : 0xFFFF; // 0 would mean "no checksum"

    uint8_t out_ttl = uint8_t(is_multicast(dst) ? send_mc_ttl : send_ttl);
    // the local copy of a multicast (unless it's going out on loopback anyway)
    if (is_multicast(dst) && loop && !r.netif->is_loopback()) {
      ip_output(copy_of(*packet.operator->()), src, dst, PROTO_UDP, out_ttl, &loopback());
    }
    if (int64_t error = ip_output(packet, src, dst, PROTO_UDP, out_ttl, r.netif)) co_return error;
    co_return int64_t(len);
  }

  // ------------------------------------------------------------------
  // Receiving
  // ------------------------------------------------------------------

  sync<int64_t> recvfrom(IoBuffer &data, uint64_t len, int flags, SockAddr *src) override {
    LockGuard g{lock};
    while (head == nullptr) {
      if (read_shut) co_return 0;
      if (flags & MSG_DONTWAIT) co_return Syscall::EAGAIN;
      co_await has_data.wait(lock);
      if (impl::current_thread_dead()) co_return Syscall::EINTR;
    }
    Datagram *d = head;
    uint64_t size = d->packet->length();
    uint64_t copy = size < len ? size : len; // the rest of a long datagram is lost
    data.write(0, d->packet->data(), copy);
    if (src) *src = from_inet(d->src, d->src_port);
    if (!(flags & MSG_PEEK)) {
      head = d->next;
      if (head == nullptr) tail = nullptr;
      queued -= DATAGRAM_COST;
      delete d;
      poll_queue.notify(mask_locked());
    }
    co_return int64_t((flags & MSG_TRUNC) ? size : copy);
  }

  uint32_t poll_mask() override {
    LockGuard g{lock};
    return mask_locked();
  }

  // Queues a datagram that arrived for this socket. Called by udp_input with
  // table_lock held.
  void deliver(UniqueRef<Packet> packet, Ipv4Addr src, uint16_t src_port) {
    int rcvbuf;
    {
      LockGuard g{options_lock};
      rcvbuf = options.rcvbuf;
    }
    LockGuard g{lock};
    if (read_shut) return;
    if (queued + DATAGRAM_COST > uint64_t(rcvbuf)) return; // full: UDP drops
    auto *d = new Datagram{.next = nullptr, .packet = packet, .src = src, .src_port = src_port};
    if (tail) tail->next = d;
    else head = d;
    tail = d;
    queued += DATAGRAM_COST;
    has_data.trigger();
    poll_queue.notify(mask_locked());
  }

  // How well this socket matches a datagram to dst:dst_port from
  // src:src_port: -1 not at all, more is more specific. table_lock held.
  int match_locked(Ipv4Addr dst, uint16_t dst_port, Ipv4Addr src, uint16_t src_port) const {
    if (!bound || local_port != dst_port) return -1;
    int score = 0;
    if (local_addr != IPV4_ANY) {
      if (local_addr != dst) return -1;
      score += 2;
    }
    if (connected) {
      if (peer_addr != src || peer_port != src_port) return -1;
      score += 4;
    }
    return score;
  }

  bool joined_locked(Ipv4Addr group) const {
    for (uint32_t i = 0; i < group_count; i++) {
      if (groups[i].group == group) return true;
    }
    return false;
  }

  UdpSocket *next() const { return next_socket; }

  // ------------------------------------------------------------------
  // Options
  // ------------------------------------------------------------------

  int64_t setsockopt(int level, int name, const uint8_t *value, uint32_t len) override {
    if (level != IPPROTO_IP) return SocketFile::setsockopt(level, name, value, len);

    if (name == IP_ADD_MEMBERSHIP || name == IP_DROP_MEMBERSHIP) {
      // struct ip_mreq { group; interface } (struct ip_mreqn is longer, same start)
      if (len < 8) return Syscall::EINVAL;
      uint32_t raw[2];
      memcpy(raw, value, sizeof(raw));
      Ipv4Addr group = ntoh32(raw[0]), iface = ntoh32(raw[1]);
      if (!is_multicast(group)) return Syscall::EINVAL;
      NetIf *netif = iface == IPV4_ANY ? route(group).netif : netif_with_addr(iface);
      if (netif == nullptr) return Syscall::ENODEV;
      LockGuard g{table_lock};
      return name == IP_ADD_MEMBERSHIP ? join_locked(group, netif) : drop_locked(group, netif);
    }

    int v = 0;
    if (len >= sizeof(int)) memcpy(&v, value, sizeof(int));
    else if (len >= 1) v = value[0]; // Linux takes a single byte for these too
    else return Syscall::EINVAL;

    LockGuard g{options_lock};
    switch (name) {
    case IP_TTL:
      if (v == -1) v = 64;
      if (v < 1 || v > 255) return Syscall::EINVAL;
      ttl = v;
      return 0;
    case IP_TOS: tos = v & 0xFF; return 0;
    case IP_MULTICAST_TTL:
      if (v == -1) v = 1;
      if (v < 0 || v > 255) return Syscall::EINVAL;
      multicast_ttl = v;
      return 0;
    case IP_MULTICAST_LOOP: multicast_loop = v != 0; return 0;
    case IP_MULTICAST_IF: {
      // struct in_addr, or struct ip_mreqn (its address is the second field)
      if (len < 4) return Syscall::EINVAL;
      uint32_t raw[2]{};
      memcpy(raw, value, len >= 8 ? 8 : 4);
      multicast_if = ntoh32(len >= 8 ? raw[1] : raw[0]);
      return 0;
    }
    default: return Syscall::ENOPROTOOPT;
    }
  }

  int64_t getsockopt(int level, int name, uint8_t *value, uint32_t &len) override {
    if (level != IPPROTO_IP) return SocketFile::getsockopt(level, name, value, len);
    int v = 0;
    {
      LockGuard g{options_lock};
      switch (name) {
      case IP_TTL: v = ttl; break;
      case IP_TOS: v = tos; break;
      case IP_MULTICAST_TTL: v = multicast_ttl; break;
      case IP_MULTICAST_LOOP: v = multicast_loop; break;
      case IP_MULTICAST_IF: v = int(hton32(multicast_if)); break;
      default: return Syscall::ENOPROTOOPT;
      }
    }
    len = len < sizeof(int) ? len : uint32_t(sizeof(int));
    memcpy(value, &v, len);
    return 0;
  }

private:
  uint32_t mask_locked() const {
    uint32_t mask = Poll::OUT | Poll::WRNORM; // sending never waits
    if (head || read_shut) mask |= Poll::IN | Poll::RDNORM;
    return mask;
  }

  // Would binding addr:port clash with another socket? table_lock held.
  bool conflicts_locked(Ipv4Addr addr, uint16_t port) const {
    for (UdpSocket *s = all_sockets; s; s = s->next_socket) {
      if (s == this || !s->bound || s->local_port != port) continue;
      bool overlap = s->local_addr == addr || s->local_addr == IPV4_ANY || addr == IPV4_ANY;
      if (!overlap) continue;
      bool shared = (reuse_addr && s->reuse_addr) || (reuse_port && s->reuse_port);
      if (!shared) return true;
    }
    return false;
  }

  // An unused port from the ephemeral range, or 0. table_lock held.
  uint16_t free_ephemeral_port_locked() {
    constexpr uint32_t RANGE = EPHEMERAL_LAST - EPHEMERAL_FIRST + 1;
    for (uint32_t tries = 0; tries < RANGE; tries++) {
      uint16_t port = next_ephemeral;
      next_ephemeral = port == EPHEMERAL_LAST ? EPHEMERAL_FIRST : uint16_t(port + 1);
      bool used = false;
      for (UdpSocket *s = all_sockets; s && !used; s = s->next_socket) used = s->bound && s->local_port == port;
      if (!used) return port;
    }
    return 0;
  }

  // Sending or connecting before bind binds to any address, a free port
  int64_t autobind_locked() {
    uint16_t port = free_ephemeral_port_locked();
    if (port == 0) return Syscall::EAGAIN; // like Linux, out of ports
    local_addr = IPV4_ANY;
    local_port = port;
    bound = true;
    return 0;
  }

  // Is group joined on netif by any socket (besides skip)? table_lock held.
  static bool host_joined_locked(Ipv4Addr group, NetIf *netif, const UdpSocket *skip) {
    for (UdpSocket *s = all_sockets; s; s = s->next_socket) {
      if (s == skip) continue;
      for (uint32_t i = 0; i < s->group_count; i++) {
        if (s->groups[i].group == group && s->groups[i].netif == netif) return true;
      }
    }
    return false;
  }

  int64_t join_locked(Ipv4Addr group, NetIf *netif) {
    for (uint32_t i = 0; i < group_count; i++) {
      if (groups[i].group == group && groups[i].netif == netif) return Syscall::EADDRINUSE; // like Linux
    }
    if (group_count == MAX_GROUPS) return Syscall::ENOBUFS;
    if (!host_joined_locked(group, netif, this)) netif->multicast_changed(group, true);
    groups[group_count++] = {group, netif};
    return 0;
  }

  int64_t drop_locked(Ipv4Addr group, NetIf *netif) {
    for (uint32_t i = 0; i < group_count; i++) {
      if (groups[i].group == group && groups[i].netif == netif) {
        Membership m = groups[i];
        groups[i] = groups[--group_count];
        leave_locked(m);
        return 0;
      }
    }
    return Syscall::EADDRNOTAVAIL;
  }

  // m is no longer in this socket's list: tell the interface if nobody else has it
  void leave_locked(Membership m) {
    if (!host_joined_locked(m.group, m.netif, this)) m.netif->multicast_changed(m.group, false);
  }
};

// IPv4 hands up every UDP datagram here (on the event loop)
void udp_input(UniqueRef<Packet> packet, const Ipv4Info &info) {
  if (packet->length() < sizeof(UdpHeader)) return;
  auto *h = (UdpHeader *)packet->data();
  uint16_t length = ntoh16(h->length);
  if (length < sizeof(UdpHeader) || length > packet->length()) return;
  packet->truncate(length);
  if (h->checksum != 0 &&
      checksum_finish(checksum_add(packet->data(), length, pseudo_header_sum(info.src, info.dst, PROTO_UDP, length))) != 0)
    return; // corrupted
  uint16_t src_port = ntoh16(h->src_port);
  uint16_t dst_port = ntoh16(h->dst_port);
  packet->strip(sizeof(UdpHeader));

  LockGuard g{table_lock};

  if (is_multicast(info.dst) || info.dst == IPV4_BROADCAST) {
    // Every socket bound to the port gets a copy: of a multicast, only if
    // this host joined the group (like Linux's default, IP_MULTICAST_ALL).
    // A copy that came back through loopback counts as joined on any
    // interface.
    if (is_multicast(info.dst)) {
      bool joined = false;
      for (UdpSocket *s = all_sockets; s && !joined; s = s->next()) joined = s->joined_locked(info.dst);
      if (!joined) return;
    }
    UdpSocket *last = nullptr;
    for (UdpSocket *s = all_sockets; s; s = s->next()) {
      // a socket bound to the group address (or any) listens to it
      if (s->match_locked(info.dst, dst_port, info.src, src_port) < 0) continue;
      if (last) last->deliver(copy_of(*packet.operator->()), info.src, src_port);
      last = s;
    }
    if (last) last->deliver(packet, info.src, src_port);
    return;
  }

  // Unicast: the one most specific socket
  UdpSocket *best = nullptr;
  int best_score = -1;
  for (UdpSocket *s = all_sockets; s; s = s->next()) {
    int score = s->match_locked(info.dst, dst_port, info.src, src_port);
    if (score > best_score) {
      best = s;
      best_score = score;
    }
  }
  if (best) best->deliver(packet, info.src, src_port);
  // else: ICMP port unreachable, once there's ICMP
}

[[maybe_unused]] const RegisterSocketType udp_socket{AF_INET, SOCK_DGRAM, UdpSocket::create, nullptr};
[[maybe_unused]] const RegisterProtocol udp_protocol{PROTO_UDP, udp_input};

} // namespace

} // namespace Net
