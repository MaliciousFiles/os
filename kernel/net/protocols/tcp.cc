#include "tcp.h"

#include "net/netif.h"
#include "machine/random.cc"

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
    auto h = (TcpHeader*) packet->data();
    // TODO: validate checksum
    // TODO: validate flags
    packet->strip(sizeof(TcpHeader));

    // this packet's destination is our source
    TwoHash bind_key{info.dst, h->dst_port};
    FourHash conn_key{info.dst, h->dst_port, info.src, h->src_port};

    LockGuard g{binding_lock};
    if (h->syn && !h->ack) { // inbound SYN packet
        if (auto sock = listening.get(bind_key)) {
            ((TcpSocketFile*)(*sock).operator->())->handle_packet(packet, *h, info);
            return;
        }

        // if no listening socket, reply with RST
        TcpSocketFile dummy{};
        dummy.src_ip = info.dst;
        dummy.src_port = h->dst_port;
        dummy.dst_ip = info.src;
        dummy.dst_port = h->src_port;
        dummy.seq_num.set(0);
        dummy.ack_num.set(h->seq_num+1);
        ip_output(dummy.prepare_packet(RST | ACK), route(info.src), info.dst, info.src, PROTO_TCP, DEFAULT_TTL);
    }

    // otherwise we expect the packet to go to an established connection - not just a listening server
    if (auto sock = connections.get(conn_key)) {
        ((TcpSocketFile*)(*sock).operator->())->handle_packet(packet, *h, info);
    }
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

    TcpSocketFile *sock;
    while (true) {
        LockGuard g{aq_lock};

        if (aq_head == nullptr) {
            if (nonblock) co_return Syscall::EAGAIN;
            co_await aq_push.wait(aq_lock);
            continue;
        }

        sock = aq_head;
        aq_head = aq_head->aq_next;
        waiting_length -= 1;
        break;
    }

    out = StrongRef{(OpenFile*)sock};
    *peer = from_inet(sock->src_ip, sock->src_port);

    co_return 0;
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

void TcpSocketFile::send_syn_ack(const Route &r, const TcpHeader &header, const Ipv4Info &info) {
    state = SYN_RECV;
    src_ip = info.dst;
    src_port = header.dst_port;
    dst_ip = info.src;
    dst_port = header.src_port;
    ack_num = header.seq_num+1;
    cur_route = r;

    if (transmit(prepare_packet(SYN | ACK))) { // failed transmission; drop
        delete this;
        return;
    }

    {
        LockGuard g{connection_lock};
        connections.put(four_hash(), StrongRef{self});
    }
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
        if (flags == SYN) {
            auto r = route(info.src);
            if (r.netif == nullptr) return;

            {
                LockGuard g{aq_lock};
                if (waiting_length >= backlog_length) return; // silently drop
                waiting_length += 1;
            }

            auto sock = new TcpSocketFile;
            sock->child = true;
            sock->options = options;
            sock->net_options = net_options;
            sock->tcp_options = tcp_options;
            sock->send_syn_ack(r, header, info);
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
            state = ESTABLISHED;

            LockGuard g{aq_lock};

            if (aq_tail) aq_tail = aq_tail->aq_next = this;
            else aq_tail = aq_head = this;

            aq_push.trigger();
        } else if ((flags == RST && seq_in_win(header.seq_num))
                || (flags == (RST|ACK) && header.ack_num == seq_num)) {
            // not even in accepted queue; just silently drop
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

namespace {
    struct PseudoIPv4 {
        uint32_t src;
        uint32_t dst;
        uint8_t ptcl;
        uint16_t tcp_length;
    };
    static_assert(sizeof(PseudoIPv4) == 12);
}

UniqueRef<Packet> TcpSocketFile::prepare_packet(uint8_t flags, const IoBuffer &data) {
    auto packet = UniqueRef{new Packet};
    auto *h = (TcpHeader*)packet->prepend(sizeof(TcpHeader));

    h->src_port = src_port;
    h->dst_port = dst_port;

    h->cwr = flags & CWR;
    h->ece = flags & ECE;
    h->urg = flags & URG;
    h->ack = flags & ACK;
    h->psh = flags & PSH;
    h->rst = flags & RST;
    h->syn = flags & SYN;
    h->fin = flags & FIN;

    h->seq_num = seq_num.fetch_add(data.size() + (h->syn | h->fin));
    h->ack_num = ack_num.get();

    h->window = compute_rcv_wnd();

    // we don't do any options...

    data.read(0, packet->append(data.size()), data.size());

    h->urg_ptr = 0; // todo?

    h->checksum = 0;

    uint16_t tcp_length = packet->length();
    auto *pseudo = (PseudoIPv4*)packet->prepend(sizeof(PseudoIPv4));
    pseudo->src = src_ip;
    pseudo->dst = dst_ip;
    pseudo->ptcl = IPPROTO_TCP;
    pseudo->tcp_length = tcp_length;

    checksum_finish(checksum_add(pseudo, packet->length()));
    packet->strip(sizeof(PseudoIPv4));

    return packet;
}
}