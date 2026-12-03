#include "tcp.h"

#include "net/netif.h"
#include "machine/random.cc"
#include "net/byte_order.h"

// TODO: impl all sockopts
// TODO: window scale shift factor?
// TODO: other TCP options?
namespace Net {
constexpr uint32_t PORTS = 65536;
constexpr uint32_t DEFAULT_TTL = 64;
constexpr uint16_t EPHEMERAL_START = 49152;
constexpr uint16_t EPHEMERAL_PORTS = PORTS-EPHEMERAL_START;
constexpr uint64_t MIN_RTO_MS = 200;
constexpr uint64_t CLOCK_G_MS = 10;
constexpr uint32_t MAX_RETRIES = 15;    // Linux tcp_retries2
constexpr uint32_t SYNACK_RETRIES = 5; // Linux tcp_synack_retries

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

    // valid segments sum to 0
    if (checksum_finish(checksum_add(wire, len, pseudo_header_sum(info.src, info.dst, PROTO_TCP, len))) != 0) return;

    // host-order copy
    TcpHeader h = *wire;
    h.src_port = ntoh16(h.src_port);
    h.dst_port = ntoh16(h.dst_port);
    h.seq_num = ntoh32(h.seq_num);
    h.ack_num = ntoh32(h.ack_num);
    h.window = ntoh16(h.window);
    h.urg_ptr = ntoh16(h.urg_ptr);

    SegOptions opts{};
    if (!parse_options((const uint8_t*)(wire + 1), hdr_len - sizeof(TcpHeader), opts)) return;
    packet->strip(hdr_len);

    // this packet's destination is our source
    TwoHash bind_key{info.dst, h.dst_port};
    TwoHash any_key{IPV4_ANY, h.dst_port};
    FourHash conn_key{info.dst, h.dst_port, info.src, h.src_port};

    // no table lock held while processing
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

    ((TcpSocketFile*)sock.operator->())->handle_packet(packet, h, opts, info);
}

// false = malformed
bool TcpSocketFile::parse_options(const uint8_t *p, uint32_t len, SegOptions &out) {
    uint32_t i = 0;
    while (i < len) {
        uint8_t kind = p[i];
        if (kind == 0) break;               // end of option list
        if (kind == 1) { i += 1; continue; } // no-op (padding)

        if (i + 1 >= len) return false;
        uint8_t olen = p[i + 1];
        if (olen < 2 || i + olen > len) return false;

        if (kind == 2) { // MSS
            if (olen != 4) return false;
            out.mss = (uint16_t)((p[i + 2] << 8) | p[i + 3]);
        }
        i += olen;
    }
    return true;
}

UniqueRef<Packet> TcpSocketFile::build_segment(Ipv4Addr src_ip, uint16_t src_port, Ipv4Addr dst_ip, uint16_t dst_port,
                                               uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                                               UniqueRef<Packet> payload, uint16_t mss) {
    UniqueRef<Packet> packet = payload == nullptr ? UniqueRef{new Packet} : payload;

    uint32_t opt_len = mss ? 4 : 0;
    auto *h = (TcpHeader*)packet->prepend(sizeof(TcpHeader) + opt_len);

    h->src_port = hton16(src_port);
    h->dst_port = hton16(dst_port);
    h->seq_num = hton32(seq);
    h->ack_num = hton32(ack);

    h->data_off = (sizeof(TcpHeader) + opt_len) / 4;
    h->reserved = 0;

    if (mss) {
        auto *o = (uint8_t*)(h + 1);
        o[0] = 2; // MSS
        o[1] = 4;
        o[2] = mss >> 8;
        o[3] = mss & 0xFF;
    }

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

// dest ignored, like Linux
sync<int64_t> TcpSocketFile::sendto(const IoBuffer &data, uint64_t len, int flags, const SockAddr *) {
    uint64_t sent = 0;

    LockGuard g{tcb_lock};
    while (true) {
        if (has_error()) co_return sent ? int64_t(sent) : take_error();
        if (state == CLOSE || state == LISTEN) {
            if (sent) co_return int64_t(sent);
            co_return was_connected ? Syscall::EPIPE : Syscall::ENOTCONN;
        }
        // TODO: EPIPE after shutdown(SHUT_WR)
        if (sent == len) co_return int64_t(sent);

        if (state != ESTABLISHED) { // handshake
            if (flags & MSG_DONTWAIT) co_return sent ? int64_t(sent) : Syscall::EAGAIN;
            co_await state_change.wait(tcb_lock);
            if (impl::current_thread_dead()) co_return sent ? int64_t(sent) : Syscall::EINTR;
            continue;
        }

        uint64_t room = snd_free_space();
        if (room == 0) {
            if (flags & MSG_DONTWAIT) co_return sent ? int64_t(sent) : Syscall::EAGAIN;
            co_await has_space.wait(tcb_lock);
            if (impl::current_thread_dead()) co_return sent ? int64_t(sent) : Syscall::EINTR;
            continue;
        }

        snd_queue.append(std::min(room, len - sent), [&data, &sent](char *dst, uint64_t count) {
            data.read(sent, dst, count);
            sent += count;
        });
        try_send();
    }
}

sync<int64_t> TcpSocketFile::recvfrom(IoBuffer &data, uint64_t len, int flags, SockAddr *src) {
    if (len == 0) co_return 0;
    bool waitall = (flags & MSG_WAITALL) && !(flags & MSG_PEEK);
    uint64_t got = 0;

    LockGuard g{tcb_lock};
    while (true) {
        if (!rcv_queue.empty()) {
            uint64_t n = rcv_queue.peek(0, len - got, [&data, &got](const char *bytes, uint64_t count) mutable {
                data.write(got, bytes, count);
                got += count;
            });
            if (flags & MSG_PEEK) break;
            rcv_queue.discard(n);
            maybe_send_window_update();
        }
        if (got == len || (got > 0 && !waitall)) break;

        // partial reads win over errors
        if (has_error()) {
            if (got) break;
            co_return take_error();
        }
        if (state == CLOSE || state == LISTEN) {
            if (got || was_connected) break; // EOF after a reported reset
            co_return Syscall::ENOTCONN;
        }
        // TODO: FIN received -> break (EOF)
        if (flags & MSG_DONTWAIT) {
            if (got) break;
            co_return Syscall::EAGAIN;
        }
        co_await has_data.wait(tcb_lock);
        if (impl::current_thread_dead()) {
            if (got) break;
            co_return Syscall::EINTR;
        }
    }

    if (src) *src = from_inet(dst_ip, dst_port);
    co_return int64_t(got);
}

uint32_t TcpSocketFile::poll_mask() {
    LockGuard g{tcb_lock};
    return mask_locked();
}

uint32_t TcpSocketFile::mask_locked() {
    uint32_t mask = 0;
    if (has_error()) mask |= Poll::ERR;
    if (!rcv_queue.empty()) mask |= Poll::IN | Poll::RDNORM;

    switch (state) {
        case LISTEN: {
            LockGuard g{aq_lock};
            if (aq_head != nullptr) mask |= Poll::IN | Poll::RDNORM;
            break;
        }
        case ESTABLISHED:
            if (snd_free_space() >= (uint32_t)snd_limit / 3) mask |= Poll::OUT | Poll::WRNORM;
            break;
        case CLOSE:
            if (was_connected) mask |= Poll::HUP;
            break;
        default:
            break;
    }
    return mask;
}

int64_t TcpSocketFile::bind(const SockAddr &addr) {
    LockGuard g{tcb_lock};
    return bind_locked(addr);
}

int64_t TcpSocketFile::bind_locked(const SockAddr &addr) {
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

    bound_key = two_hash();
    bindings.put(bound_key, StrongRef{self});
    return 0;
}

int64_t TcpSocketFile::listen(int backlog) {
    LockGuard g{tcb_lock};
    if (state != CLOSE && state != LISTEN) return Syscall::EINVAL;
    if (src_port == 0) {
        if (int64_t errno = bind_locked(from_inet(0, 0))) return errno;
    }

    if (state != LISTEN) {
        state = LISTEN;
        LockGuard g2{listening_lock};
        listening.put(two_hash(), StrongRef{self});
    }

    LockGuard g2{aq_lock};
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
    // no mask_locked(): would invert lock order
    poll_queue.notify(Poll::IN | Poll::RDNORM);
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
    LockGuard g{tcb_lock};
    if (state == SYN_SENT) co_return Syscall::EALREADY;
    if (state == ESTABLISHED) co_return Syscall::EISCONN;
    if (state != CLOSE) co_return Syscall::EINVAL;
    if (src_port == 0) {
        if (int64_t errno = bind_locked(from_inet(0, 0))) co_return errno;
    }

    if (int64_t ret = to_inet(addr, dst_ip, dst_port)) co_return ret;
    if (dst_ip == IPV4_BROADCAST) {
        dst_ip = dst_port = 0;
        co_return Syscall::ENETUNREACH;
    }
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

    // narrow wildcard bind: checksum and conn key need the real addr
    if (src_ip == IPV4_ANY) src_ip = cur_route.src;

    // everything before the SYN: the reply may beat transmit()
    init_iss();
    rcv_mss = route_mss();
    state = SYN_SENT;
    {
        LockGuard g2{connection_lock};
        connections.put(four_hash(), StrongRef{self});
    }
    if (auto errno = transmit(prepare_packet(SYN, {}, rcv_mss))) {
        {
            LockGuard g2{connection_lock};
            connections.remove(four_hash());
        }
        state = CLOSE;
        rto_due = 0;
        src_ip = bound_key.src_ip;
        dst_ip = dst_port = 0;
        co_return errno;
    }

    if (nonblock) co_return Syscall::EINPROGRESS;
    while (state == SYN_SENT) {
        co_await state_change.wait(tcb_lock);
        if (impl::current_thread_dead()) co_return Syscall::EINTR; // keeps connecting, like Linux
    }
    if (state == ESTABLISHED) co_return 0;
    int64_t errno = take_error();
    co_return errno ? errno : Syscall::ECONNREFUSED;
}

int64_t TcpSocketFile::shutdown(int how) {
    // TODO
}

int64_t TcpSocketFile::send_syn_ack(const Route &r, const TcpHeader &header, const SegOptions &opts, const Ipv4Info &info) {
    LockGuard g{tcb_lock};
    state = SYN_RECV;
    src_ip = info.dst;
    src_port = header.dst_port;
    dst_ip = info.src;
    dst_port = header.src_port;
    cur_route = r;

    init_iss();
    rcv_nxt = header.seq_num + 1;
    buf_right_edge = rcv_nxt;
    snd_wnd = header.window;
    rcv_mss = route_mss();
    snd_mss = std::min<uint32_t>(opts.mss ? opts.mss : DEFAULT_MSS, rcv_mss);

    {
        LockGuard g2{connection_lock};
        connections.put(four_hash(), StrongRef{self});
    }
    if (auto errno = transmit(prepare_packet(SYN | ACK, {}, rcv_mss))) {
        LockGuard g2{connection_lock};
        connections.remove(four_hash());
        rto_due = 0;
        return errno;
    }
    return 0;
}

void TcpSocketFile::abort(int64_t errno, bool unbind) {
    state = CLOSE;

    {
        LockGuard g{connection_lock};
        connections.remove(four_hash());
    }

    if (unbind) { // TODO: maybe just if state was SYN_SENT?
        LockGuard g{binding_lock};
        bindings.remove(bound_key);
    }

    set_error(errno);
    rto_due = 0; // lazy cancel

    state_change.trigger();
    has_data.trigger();
    has_space.trigger();
    poll_queue.notify(mask_locked());
}

void TcpSocketFile::handle_packet(UniqueRef<Packet> packet, TcpHeader header, const SegOptions &opts, const Ipv4Info &info) {
    LockGuard g{tcb_lock};

    if (state == LISTEN) {
        if (header.ack) {
            send_rst(header, packet->length(), info);
            return;
        }
        if (header.syn) {
            auto r = route(info.src);
            if (r.netif == nullptr) return;

            {
                LockGuard g2{aq_lock};
                // drop; client retransmits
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

            if (sock->send_syn_ack(r, header, opts, info) != 0) {
                LockGuard g2{aq_lock};
                syn_queue_len -= 1;
            }
        }
    } else if (state == SYN_SENT) {
        if (header.ack && !ack_acceptable(header.ack_num)) {
            send_rst(header, packet->length(), info);
            return;
        }
        if (header.rst) {
            if (header.ack) { // refused
                abort(Syscall::ECONNREFUSED, true);
            }
            return;
        }
        if (header.syn && header.ack) {
            rcv_nxt = header.seq_num + 1;
            buf_right_edge = rcv_nxt;
            snd_una = header.ack_num;
            snd_wnd = header.window;
            snd_mss = std::min<uint32_t>(opts.mss ? opts.mss : DEFAULT_MSS, rcv_mss);
            ack_advanced();
            state = ESTABLISHED;
            was_connected = true;

            if (auto errno = transmit(prepare_packet(ACK))) {
                abort(errno, true);
                return;
            }
            state_change.trigger();
            poll_queue.notify(mask_locked()); // OUT for nonblocking connect
            // TODO: data on SYN-ACK
        }
        // TODO: simultaneous open
    } else if (state == SYN_RECV) {
        if (header.rst) {
            if (seq_in_win(header.seq_num)) {
                leave_syn_queue();
                abort(Syscall::ECONNREFUSED, false);
            }
            return;
        }
        if (header.syn && !header.ack && seq_eq(header.seq_num, rcv_nxt - 1)) {
            // retransmitted SYN: resend SYN-ACK
            transmit(prepare_packet_at(snd_una, SYN | ACK, {}, rcv_mss));
            return;
        }
        if (header.ack) {
            if (!ack_acceptable(header.ack_num)) {
                send_rst(header, packet->length(), info); // RST <SEQ=SEG.ACK>
                return;
            }

            StrongRef p{parent};
            if (p == nullptr) { // listener gone
                transmit(prepare_packet(RST));
                abort(Syscall::ECONNABORTED, false);
                return;
            }

            snd_una = header.ack_num;
            snd_wnd = header.window;
            ack_advanced();
            state = ESTABLISHED;
            was_connected = true;
            state_change.trigger();

            // final ACK may carry data
            process_segment(packet, header, info);

            ((TcpSocketFile*)p.operator->())->enqueue_accept(StrongRef{self});
        }
    } else if (state == ESTABLISHED) {
        process_segment(packet, header, info);
    }
}

void TcpSocketFile::process_segment(UniqueRef<Packet> &packet, const TcpHeader &h, const Ipv4Info &info) {
    // 1. acceptability
    uint32_t seg_len = packet->length() + h.fin;
    uint32_t rcv_wnd = seq_lt(rcv_nxt, buf_right_edge) ? buf_right_edge - rcv_nxt : 0;
    bool acceptable;
    if (seg_len == 0) acceptable = rcv_wnd == 0 ? seq_eq(h.seq_num, rcv_nxt) : seq_in_win(h.seq_num);
    else acceptable = rcv_wnd != 0 && (seq_in_win(h.seq_num) || seq_in_win(h.seq_num + seg_len - 1));
    if (!acceptable) {
        if (!h.rst) transmit(prepare_packet(ACK));
        return;
    }

    // 2. RST (RFC 5961): exact = reset, else challenge ACK
    if (h.rst) {
        if (seq_eq(h.seq_num, rcv_nxt)) abort(Syscall::ECONNRESET, !child);
        else transmit(prepare_packet(ACK));
        return;
    }

    // 3. SYN: challenge ACK
    if (h.syn) {
        transmit(prepare_packet(ACK));
        return;
    }

    // 4. ACK required
    if (!h.ack) return;

    // 5. ACK
    if (seq_lt(snd_nxt, h.ack_num)) { // acks unsent data
        transmit(prepare_packet(ACK));
        return;
    }
    if (seq_lt(snd_una, h.ack_num)) {
        snd_queue.discard(h.ack_num - snd_una);
        snd_una = h.ack_num;
        ack_advanced();
        has_space.trigger();
        poll_queue.notify(mask_locked());
    }
    if (seq_le(snd_una, h.ack_num)) {
        snd_wnd = h.window; // TODO: SND.WL1/WL2
        if (snd_wnd == 0) rto_retries = 0; // answered a zero-window probe: peer's alive
    }
    try_send(); // window may have opened / Nagle released

    // TODO: URG

    // 6. data
    uint32_t len = packet->length();
    if (len == 0) return; // never ACK a pure ACK

    uint32_t seq = h.seq_num;
    if (seq_lt(seq, rcv_nxt)) {
        uint32_t dup = rcv_nxt - seq;
        if (dup >= len) { // all old
            transmit(prepare_packet(ACK));
            return;
        }
        packet->strip(dup);
        seq = rcv_nxt;
    }
    packet->truncate(buf_right_edge - seq);

    if (seq_eq(seq, rcv_nxt)) {
        append_in_order(*packet.operator->());
        drain_ooo();
        has_data.trigger();
        poll_queue.notify(mask_locked());
    } else {
        queue_ooo(seq, packet); // ACK below is a dup ACK
    }

    // TODO: FIN (teardown)

    transmit(prepare_packet(ACK)); // TODO: delayed ACK
}

void TcpSocketFile::append_in_order(Packet &packet) {
    const uint8_t *src = packet.data();
    uint64_t n = rcv_queue.append(packet.length(), [&src](char *dst, uint64_t count) {
        memcpy(dst, src, count);
        src += count;
    });
    rcv_nxt += n;
}

void TcpSocketFile::queue_ooo(uint32_t seq, UniqueRef<Packet> &packet) {
    // charge whole frames
    if ((uint64_t)(ooo_count + 1) * FRAME_SIZE > (uint64_t)buf_limit) return;

    OooSegment **at = &ooo_head;
    while (*at && seq_lt((*at)->seq, seq)) at = &(*at)->next;
    // duplicate
    if (*at && seq_eq((*at)->seq, seq) && (*at)->packet->length() >= packet->length()) return;

    *at = new OooSegment{*at, seq, packet}; // takes ownership
    ooo_count += 1;
}

void TcpSocketFile::drain_ooo() {
    // overlaps resolved here
    while (ooo_head && seq_le(ooo_head->seq, rcv_nxt)) {
        auto *s = ooo_head;
        ooo_head = s->next;
        ooo_count -= 1;

        uint32_t dup = rcv_nxt - s->seq;
        if (dup < s->packet->length()) {
            s->packet->strip(dup);
            append_in_order(*s->packet.operator->());
        }
        delete s;
    }
}

// window update after a read
void TcpSocketFile::maybe_send_window_update() {
    if (state != ESTABLISHED) return; // TODO: CLOSE_WAIT etc.

    uint32_t new_edge = rcv_nxt + std::min(rcv_free_space(), MAX_WIRE_WND);
    uint32_t thresh = std::min<uint32_t>(rcv_mss, buf_limit / 2); // SWS
    if (seq_lt(buf_right_edge, new_edge) && new_edge - buf_right_edge >= thresh) {
        transmit(prepare_packet(ACK));
    }
}

// sends what the window, Nagle and cork allow
void TcpSocketFile::try_send() {
    int nodelay, cork;
    {
        LockGuard g{tcp_options_lock};
        nodelay = tcp_options.nodelay;
        cork = tcp_options.cork;
    }

    while (true) {
        uint32_t in_flight = snd_nxt - snd_una;
        uint64_t unsent = snd_queue.size() - in_flight;
        uint32_t room = snd_wnd > in_flight ? snd_wnd - in_flight : 0;
        uint32_t n = std::min<uint64_t>({unsent, snd_mss, room});
        if (n == 0) {
            // zero window, nothing in flight: the RTO timer sends probes
            if (unsent > 0 && room == 0 && in_flight == 0 && !rto_due) {
                rto_first = rdtsc();
                rto_due = rto_first + rto;
                arm_timer();
            }
            break;
        }

        // not enough data for a full segment
        if (unsent < snd_mss) {
            if (cork) break;
            if (!nodelay && in_flight > 0) break; // Nagle
        }

        transmit(prepare_packet(ACK | (n == unsent ? PSH : 0), queue_payload(in_flight, n)));
    }
}

// n bytes of snd_queue from offset, in a new packet
UniqueRef<Packet> TcpSocketFile::queue_payload(uint32_t offset, uint32_t n) {
    auto payload = UniqueRef{new Packet};
    snd_queue.peek(offset, n, [&payload](const char *bytes, uint64_t count) {
        memcpy(payload->append(count), bytes, count);
    });
    return payload;
}

// snd_una just advanced
void TcpSocketFile::ack_advanced() {
    uint64_t now = rdtsc();
    if (rtt_timing && seq_ge(snd_una, rtt_seq)) {
        rtt_sample(now - rtt_start);
        rtt_timing = false;
    }
    rto_retries = 0;
    rto_due = snd_una == snd_nxt ? 0 : now + rto; // stop, or restart (lazy)
    if (rto_due) {
        rto_first = now;
        arm_timer();
    }
}

void TcpSocketFile::rtt_sample(uint64_t r) {
    if (!has_rtt) {
        srtt = r;
        rttvar = r / 2;
        has_rtt = true;
    } else {
        uint64_t err = srtt > r ? srtt - r : r - srtt;
        rttvar = (3 * rttvar + err) / 4;
        srtt = (7 * srtt + r) / 8;
    }
    rto = srtt + std::max(ms_to_tsc(CLOCK_G_MS), 4 * rttvar);
    rto = std::min(std::max(rto, ms_to_tsc(MIN_RTO_MS)), rto_max());
}

uint64_t TcpSocketFile::rto_max() {
    LockGuard g{tcp_options_lock};
    return ms_to_tsc(tcp_options.rto_max_ms);
}

// after changing any *_due
void TcpSocketFile::arm_timer() {
    uint64_t due = next_due();
    if (due == 0) return; // cancelled: let it fire and find nothing
    if (!timer_pending) {
        timer_pending = true;
        timer_ref = StrongRef<OpenFile>{self};
        timer_at = due;
        impl::timer_insert(&timer_node, due);
    } else if (due < timer_at && impl::timer_move(&timer_node, due)) {
        timer_at = due;
    } // else: later (lazy), or already firing (run_timer rearms)
}

void TcpSocketFile::TcpTimer::fire() {
    run_timer(sock->timer_ref); // queues it; nobody writes timer_ref while pending
}

async<void> TcpSocketFile::run_timer(StrongRef<OpenFile> ref) {
    auto *s = (TcpSocketFile*)ref.operator->();
    LockGuard g{s->tcb_lock};
    s->timer_pending = false;
    s->timer_ref = nullptr; // ref keeps us alive until we return
    s->on_timer();
    co_return;
}

void TcpSocketFile::on_timer() {
    uint64_t now = rdtsc();
    if (rto_due && rto_due <= now) on_rto(now);
    arm_timer(); // whatever is still due
}

void TcpSocketFile::on_rto(uint64_t now) {
    rto_due = 0;
    rtt_timing = false; // Karn: no samples from retransmitted data

    uint32_t limit;
    int user_timeout;
    {
        LockGuard g{tcp_options_lock};
        limit = state == SYN_SENT ? tcp_options.syncnt : state == SYN_RECV ? SYNACK_RETRIES : MAX_RETRIES;
        user_timeout = tcp_options.user_timeout;
    }
    bool timed_out = user_timeout > 0 && state != SYN_SENT && state != SYN_RECV
                     && now - rto_first >= ms_to_tsc(user_timeout);
    if (rto_retries >= limit || timed_out) {
        if (state == SYN_RECV) leave_syn_queue();
        abort(Syscall::ETIMEDOUT, !child);
        return;
    }
    rto_retries += 1;
    rto = std::min(rto * 2, rto_max());

    if (state == SYN_SENT) {
        transmit(prepare_packet_at(snd_una, SYN, {}, rcv_mss));
    } else if (state == SYN_RECV) {
        transmit(prepare_packet_at(snd_una, SYN | ACK, {}, rcv_mss));
    } else if (state == ESTABLISHED) {
        uint32_t in_flight = snd_nxt - snd_una;
        if (in_flight > 0) { // oldest segment only, until congestion control
            uint32_t n = std::min(snd_mss, in_flight);
            transmit(prepare_packet_at(snd_una, ACK | (n == in_flight ? PSH : 0), queue_payload(0, n)));
        } else if (!snd_queue.empty()) { // zero-window probe: 1 byte past the window
            transmit(prepare_packet(ACK, queue_payload(0, 1)));
        } else {
            return;
        }
    } else {
        return; // TODO: teardown states
    }
    rto_due = now + rto;
}

int64_t TcpSocketFile::getsockname(SockAddr &out) {
    out = from_inet(src_ip, src_port);
    return 0;
}

int64_t TcpSocketFile::getpeername(SockAddr &out) {
    out = from_inet(dst_ip, dst_port);
    return 0;
}

UniqueRef<Packet> TcpSocketFile::prepare_packet(uint8_t flags, UniqueRef<Packet> payload, uint16_t mss) {
    uint32_t len = payload == nullptr ? 0 : payload->length();
    uint32_t seq = snd_nxt;
    snd_nxt += len + !!(flags & SYN) + !!(flags & FIN);

    if (snd_nxt != seq) { // uses sequence space: time it, make sure it's retransmitted
        uint64_t now = rdtsc();
        if (!rtt_timing) {
            rtt_timing = true;
            rtt_seq = snd_nxt;
            rtt_start = now;
        }
        if (!rto_due) {
            rto_due = now + rto;
            rto_first = now;
            arm_timer();
        }
    }
    return prepare_packet_at(seq, flags, payload, mss);
}

UniqueRef<Packet> TcpSocketFile::prepare_packet_at(uint32_t seq, uint8_t flags, UniqueRef<Packet> payload, uint16_t mss) {
    return build_segment(src_ip, src_port, dst_ip, dst_port, seq, rcv_nxt, flags, compute_rcv_wnd(), payload, mss);
}
}