#include "tcp.h"

#include "net/netif.h"
#include "machine/random.cc"
#include "net/byte_order.h"

// TODO: impl all sockopts
// TODO: MSS
// TODO: window scale shift factor?
// TODO: other TCP options?
namespace Net {
constexpr uint32_t PORTS = 65536;
constexpr uint32_t DEFAULT_TTL = 64;
constexpr uint16_t EPHEMERAL_START = 49152;
constexpr uint16_t EPHEMERAL_PORTS = PORTS-EPHEMERAL_START;

// one per port, then the buckets are just each IP double-bound to that port
SpinLock listening_lock;
impl::ChainingHashMap<StrongRef<impl::OpenFile>, TcpSocketFile::TwoHash> listening{PORTS,
    [](TcpSocketFile::TwoHash key) constexpr noexcept -> uint64_t { return key.src_port; }};
SpinLock connection_lock;
impl::ChainingHashMap<StrongRef<impl::OpenFile>, TcpSocketFile::FourHash> connections{32, TcpSocketFile::FourHash::hash};
SpinLock binding_lock;
impl::ChainingHashMap<StrongRef<impl::OpenFile>, TcpSocketFile::TwoHash> bindings{32, TcpSocketFile::TwoHash::hash};

void TcpSocketFile::tcp_handler(UniqueRef<Packet> packet, const Ipv4Info &info) {
    ASSERT(info.protocol == PROTO_TCP);

    uint32_t len = packet->length();
    if (len < sizeof(TcpHeader)) return;

    auto *wire = (TcpHeader*) packet->data();
    uint32_t hdr_len = wire->data_off * 4;
    if (hdr_len < sizeof(TcpHeader) || hdr_len > len) return;

    // a valid segment (checksum field included) sums to zero
    if (checksum_finish(checksum_add(wire, len, pseudo_header_sum(info.src, info.dst, PROTO_TCP, len))) != 0) return;

    // host-order copy; everything past this point uses h, never the wire header
    TcpHeader h = *wire;
    h.src_port = ntoh16(h.src_port);
    h.dst_port = ntoh16(h.dst_port);
    h.seq_num = ntoh32(h.seq_num);
    h.ack_num = ntoh32(h.ack_num);
    h.window = ntoh16(h.window);
    h.urg_ptr = ntoh16(h.urg_ptr);

    // TODO: parse options (MSS)
    packet->strip(hdr_len);

    // this packet's destination is our source
    TwoHash bind_key{info.dst, h.dst_port};
    TwoHash any_key{IPV4_ANY, h.dst_port};
    FourHash conn_key{info.dst, h.dst_port, info.src, h.src_port};

    // copy the ref out under each lock, then process with no table lock held
    StrongRef<OpenFile> sock{};
    {
        LockGuard g{connection_lock};
        if (auto s = connections.get(conn_key)) sock = *s;
    }
    if (sock == nullptr) {
        LockGuard g{listening_lock};
        if (auto s = listening.get(bind_key)) sock = *s;
        else if (auto s = listening.get(any_key)) sock = *s;
    }

    if (sock == nullptr) {
        send_rst(h, packet->length(), info);
        return;
    }

    ((TcpSocketFile*)sock.operator->())->handle_packet(packet, h, info);
}

UniqueRef<Packet> TcpSocketFile::build_segment(Ipv4Addr src_ip, uint16_t src_port, Ipv4Addr dst_ip, uint16_t dst_port,
                                               uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                                               const IoBuffer &data) {
    auto packet = UniqueRef{new Packet};
    auto *h = (TcpHeader*)packet->prepend(sizeof(TcpHeader));

    h->src_port = hton16(src_port);
    h->dst_port = hton16(dst_port);
    h->seq_num = hton32(seq);
    h->ack_num = hton32(ack);

    h->data_off = sizeof(TcpHeader) / 4; // no options yet
    h->reserved = 0;

    h->cwr = flags & CWR;
    h->ece = flags & ECE;
    h->urg = flags & URG;
    h->ack = flags & ACK;
    h->psh = flags & PSH;
    h->rst = flags & RST;
    h->syn = flags & SYN;
    h->fin = flags & FIN;

    h->window = hton16(window);
    h->urg_ptr = 0; // todo?

    data.read(0, packet->append(data.size()), data.size());

    // checksum covers the pseudo-header (host-order addresses; pseudo_header_sum handles that) + header + payload
    h->checksum = 0;
    uint16_t tcp_length = packet->length();
    h->checksum = checksum_finish(checksum_add(h, tcp_length, pseudo_header_sum(src_ip, dst_ip, PROTO_TCP, tcp_length)));

    return packet;
}

// need to RST a segment that doesn't have a socket. h is host-order
void TcpSocketFile::send_rst(const TcpHeader &h, uint32_t data_len, const Ipv4Info &info) {
    if (h.rst) return; // never RST a RST

    auto r = route(info.src);
    if (!r.netif) return;

    // if they sent an ACK, our RST takes its seq from it; otherwise ACK everything they sent
    auto p = h.ack
        ? build_segment(info.dst, h.dst_port, info.src, h.src_port, h.ack_num, 0, RST, 0)
        : build_segment(info.dst, h.dst_port, info.src, h.src_port, 0, h.seq_num + data_len + h.syn + h.fin, RST | ACK, 0);
    ip_output(p, r, info.dst, info.src, PROTO_TCP, DEFAULT_TTL);
}

int64_t TcpSocketFile::transmit(UniqueRef<Packet> packet) {
    if (netif_gen() != cur_route.netif_gen) { // reroute!
        cur_route = route(dst_ip);
        if (!cur_route.netif) {
            // TODO: shutdown?
            return Syscall::ECONNABORTED; // ?
        }
    }

    int ttl; { LockGuard g{net_options_lock}; ttl = net_options.ttl; }
    ip_output(packet, cur_route, src_ip, dst_ip, PROTO_TCP, ttl);
    return 0;
}

sync<int64_t> TcpSocketFile::sendto(const IoBuffer &data, uint64_t len, int flags, const SockAddr *dest) {
    // TODO
}

sync<int64_t> TcpSocketFile::recvfrom(IoBuffer &data, uint64_t len, int flags, SockAddr *src) {
    // TODO
}

uint32_t TcpSocketFile::poll_mask() {
    // TODO: implement polling
}

int64_t TcpSocketFile::bind(const SockAddr &addr) {
    if (src_port != 0 || state != CLOSE) return Syscall::EINVAL;
    if (int64_t errno = to_inet(addr, src_ip, src_port)) return errno;

    if (src_ip != IPV4_ANY && !is_loopback(src_ip)) { // we can always bind to a loopback address
        bool found = false;
        for (auto *n = netifs(); n; n = n->next_registered) {
            if (n->addr != src_ip) continue;
            found = true;
            break;
        }
        if (!found) { // these are not the droids you are looking for
            src_ip = src_port = 0;
            return Syscall::EADDRNOTAVAIL;
        }
    }

    LockGuard g{binding_lock};
    if (src_port == 0) {
        uint16_t start_port = (random() % EPHEMERAL_PORTS) + EPHEMERAL_START;
        src_port = start_port;
        do {
            if (!bindings.get(two_hash()).has_value()) break;
            src_port = src_port + 1;
            if (src_port == 0) src_port = EPHEMERAL_START; // "modulo"
        } while (src_port != start_port || (src_port = 0));
        if (src_port == 0) { // out of ephemeral ports!
            src_ip = 0;
            return Syscall::EADDRINUSE;
        }
    }

    if (bindings.get(two_hash()).has_value()) { // already bound
        src_ip = src_port = 0;
        return Syscall::EADDRINUSE;
    }

    bindings.put(two_hash(), StrongRef{self});
    return 0;
}

int64_t TcpSocketFile::listen(int backlog) {
    if (state != CLOSE && state != LISTEN) return Syscall::EINVAL;
    if (src_ip == 0) {
        if (int64_t errno = bind(from_inet(0, 0))) return errno;
    }

    if (state != LISTEN) {
        state = LISTEN;
        LockGuard g{listening_lock};
        listening.put(two_hash(), StrongRef{self});
    }

    backlog_length = backlog;
    return 0;
}

sync<int64_t> TcpSocketFile::accept(StrongRef<OpenFile> &out, SockAddr *peer, bool nonblock) {
    if (state != LISTEN) co_return Syscall::EINVAL;

    while (true) {
        LockGuard g{aq_lock};

        if (aq_head == nullptr) {
            if (nonblock) co_return Syscall::EAGAIN;
            co_await aq_push.wait(aq_lock);
            continue;
        }

        out = aq_head;
        auto *sock = (TcpSocketFile*)out.operator->();
        aq_head = sock->aq_next;
        sock->aq_next = nullptr;
        if (aq_head == nullptr) aq_tail = nullptr;
        accept_queue_len -= 1;
        break;
    }

    auto *sock = (TcpSocketFile*)out.operator->();
    *peer = from_inet(sock->dst_ip, sock->dst_port);

    co_return 0;
}

// called on the listener by a child that just reached ESTABLISHED
void TcpSocketFile::enqueue_accept(StrongRef<OpenFile> sock) {
    auto *s = (TcpSocketFile*)sock.operator->();

    LockGuard g{aq_lock};
    syn_queue_len -= 1;
    accept_queue_len += 1;

    if (aq_tail) aq_tail->aq_next = sock;
    else aq_head = sock;
    aq_tail = s;

    aq_push.trigger();
}

// called on a child that dies in SYN_RECV, to free its slot in the listener's backlog
void TcpSocketFile::leave_syn_queue() {
    StrongRef p{parent};
    if (p == nullptr) return;
    auto *listener = (TcpSocketFile*)p.operator->();

    LockGuard g{listener->aq_lock};
    listener->syn_queue_len -= 1;
}

sync<int64_t> TcpSocketFile::connect(const SockAddr &addr, bool nonblock) {
    // TODO: AF_UNSPEC
    if (state == SYN_SENT && nonblock) co_return Syscall::EALREADY; // already trying to connect
    if (state != CLOSE) co_return Syscall::EINVAL;
    if (dst_ip != 0) co_return Syscall::EISCONN;
    if (dst_ip == IPV4_BROADCAST) co_return Syscall::ENETUNREACH;
    if (src_ip == 0) {
        if (int64_t errno = bind(from_inet(0, 0))) co_return errno;
    }

    if (int64_t ret = to_inet(addr, dst_ip, dst_port)) co_return ret;
    if (dst_port == 0) {
        dst_ip = 0;
        co_return Syscall::ECONNREFUSED;
    }
    if (dst_ip == IPV4_ANY) dst_ip = IPV4_LOOPBACK;

    cur_route = route(dst_ip);
    if (!cur_route.netif) {
        dst_ip = dst_port = 0;
        co_return Syscall::ENETUNREACH;
    }

    {
        LockGuard g{connection_lock};
        connections.put(four_hash(), StrongRef{self});
    }

    if (auto errno = transmit(prepare_packet(SYN))) co_return errno;

    state = SYN_SENT;
    if (!nonblock) co_return co_await wait_for_syn_ack; // TODO: timeout/retransmission
    co_return 0;
}

int64_t TcpSocketFile::shutdown(int how) {
    // TODO
}

int64_t TcpSocketFile::send_syn_ack(const Route &r, const TcpHeader &header, const Ipv4Info &info) {
    state = SYN_RECV;
    src_ip = info.dst;
    src_port = header.dst_port;
    dst_ip = info.src;
    dst_port = header.src_port;
    ack_num = header.seq_num+1;
    cur_route = r;

    if (auto errno = transmit(prepare_packet(SYN | ACK))) return errno;

    LockGuard g{connection_lock};
    connections.put(four_hash(), StrongRef{self});
    return 0;
}

void TcpSocketFile::abort(int64_t errno, bool unbind) { // TODO: seterrno always just is_nonblocking()?
    state = CLOSE;

    {
        LockGuard g{connection_lock};
        connections.remove(four_hash());
    }

    if (unbind) { // TODO: maybe just if state was SYN_SENT?
        LockGuard g{binding_lock};
        bindings.remove(two_hash());
    }

    set_error(errno);
}

void TcpSocketFile::handle_packet(UniqueRef<Packet> packet, TcpHeader header, const Ipv4Info &info) {
    auto flags = (header.cwr ? CWR : 0)
        | (header.ece ? ECE : 0)
        | (header.urg ? URG : 0)
        | (header.ack ? ACK : 0)
        | (header.psh ? PSH : 0)
        | (header.rst ? RST : 0)
        | (header.syn ? SYN : 0)
        | (header.fin ? FIN : 0);

    if (state == LISTEN) {
        if (header.ack) {
            send_rst(header, packet->length(), info);
            return;
        }
        if (header.syn) {
            auto r = route(info.src);
            if (r.netif == nullptr) return;

            {
                LockGuard g{aq_lock};
                // silently drop; the client will retransmit, maybe after accept() has made room
                if (accept_queue_len >= backlog_length || syn_queue_len >= backlog_length) return;
                syn_queue_len += 1;
            }

            TcpSocketFile *sock;
            auto ref = make_socket(sock);
            sock->child = true;
            sock->parent = self;
            sock->options = options;
            sock->net_options = net_options;
            sock->tcp_options = tcp_options;

            if (sock->send_syn_ack(r, header, info) != 0) {
                LockGuard g{aq_lock};
                syn_queue_len -= 1;
            }
        }
    } else if (state == SYN_SENT) {
        if (flags == (SYN | ACK)) {
            if (auto errno = transmit(prepare_packet(ACK))) {
                abort(errno, true);
                wait_for_syn_ack.set(Syscall::ECONNREFUSED);
                return;
            }
            state = ESTABLISHED;
            ack_num = header.seq_num+1;
            wait_for_syn_ack.set(0);
        } else if (flags == (RST | ACK) && header.ack_num == seq_num) {
            abort(Syscall::ECONNREFUSED, true);
            wait_for_syn_ack.set(Syscall::ECONNREFUSED);
        }
    } else if (state == SYN_RECV) {
        if (flags == ACK) {
            StrongRef p{parent};
            if (p == nullptr) { // listener closed; nobody will ever accept us
                transmit(prepare_packet(RST));
                abort(Syscall::ECONNABORTED, false);
                return;
            }

            state = ESTABLISHED;
            ((TcpSocketFile*)p.operator->())->enqueue_accept(StrongRef{self});
        } else if ((flags == RST && seq_in_win(header.seq_num))
                || (flags == (RST|ACK) && header.ack_num == seq_num)) {
            // not even in accepted queue; just silently drop
            leave_syn_queue();
            abort(Syscall::ECONNREFUSED, false);
        }
    } else if (state == ESTABLISHED) {
        if (flags == ACK) {
            // TODO:
        } else if (flags & RST && seq_eq(header.seq_num, ack_num)) { // valid RST
            abort(Syscall::ECONNRESET, !child);
        } else if (flags & RST && seq_in_win(header.seq_num)) { // stale/invalid; send Challenge ACK
            transmit(prepare_packet(ACK));
        }

        if (seq_in_win(header.seq_num)) {

        }
    }
}

int64_t TcpSocketFile::getsockname(SockAddr &out) {
    out = from_inet(src_ip, src_port);
    return 0;
}

int64_t TcpSocketFile::getpeername(SockAddr &out) {
    out = from_inet(dst_ip, dst_port);
    return 0;
}

UniqueRef<Packet> TcpSocketFile::prepare_packet(uint8_t flags, const IoBuffer &data) {
    uint32_t seq = seq_num.fetch_add(data.size() + !!(flags & SYN) + !!(flags & FIN));
    return build_segment(src_ip, src_port, dst_ip, dst_port, seq, ack_num.get(), flags, compute_rcv_wnd(), data);
}
}