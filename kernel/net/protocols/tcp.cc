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

        // nothing (more) to read; anything already copied is returned instead of an error
        if (has_error()) {
            if (got) break;
            co_return take_error();
        }
        if (state == CLOSE || state == LISTEN) {
            if (got || was_connected) break; // after a reset whose error was already reported: EOF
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
            LockGuard g{aq_lock}; // lock order: tcb_lock -> own aq_lock
            if (aq_head != nullptr) mask |= Poll::IN | Poll::RDNORM;
            break;
        }
        case ESTABLISHED:
            mask |= Poll::OUT | Poll::WRNORM; // TODO: only with send buffer space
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
    // can't take our tcb_lock for mask_locked here (the child holds its own: wrong order), but this is the only change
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
    {
        LockGuard g{tcb_lock};
        if (state == SYN_SENT) co_return Syscall::EALREADY; // already trying to connect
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

        // a wildcard bind gets narrowed to the outgoing interface's address; the checksum and our
        // connections key must use the address the peer will actually send to
        if (src_ip == IPV4_ANY) src_ip = cur_route.src;

        // set everything up before the SYN leaves; the reply can arrive before transmit returns
        init_iss();
        state = SYN_SENT;
        if (auto errno = transmit(prepare_packet(SYN))) {
            state = CLOSE;
            src_ip = bound_key.src_ip;
            dst_ip = dst_port = 0;
            co_return errno;
        }

        {
            LockGuard g2{connection_lock};
            connections.put(four_hash(), StrongRef{self});
        }
    }

    if (!nonblock) co_return co_await wait_for_syn_ack; // TODO: timeout/retransmission
    co_return 0;
}

int64_t TcpSocketFile::shutdown(int how) {
    // TODO
}

int64_t TcpSocketFile::send_syn_ack(const Route &r, const TcpHeader &header, const Ipv4Info &info) {
    LockGuard g{tcb_lock};
    state = SYN_RECV;
    src_ip = info.dst;
    src_port = header.dst_port;
    dst_ip = info.src;
    dst_port = header.src_port;
    cur_route = r;

    init_iss();
    rcv_nxt = header.seq_num + 1; // their SYN takes one sequence number
    buf_right_edge = rcv_nxt;
    snd_wnd = header.window;

    if (auto errno = transmit(prepare_packet(SYN | ACK))) return errno;

    LockGuard g2{connection_lock};
    connections.put(four_hash(), StrongRef{self});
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

    // blocked readers see the error; pollers see ERR/HUP
    has_data.trigger();
    poll_queue.notify(mask_locked());
}

void TcpSocketFile::handle_packet(UniqueRef<Packet> packet, TcpHeader header, const Ipv4Info &info) {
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
            if (header.ack) { // the ACK is acceptable (checked above): they refused us
                abort(Syscall::ECONNREFUSED, true);
                wait_for_syn_ack.set(Syscall::ECONNREFUSED);
            }
            return;
        }
        if (header.syn && header.ack) {
            rcv_nxt = header.seq_num + 1; // their SYN takes one sequence number
            buf_right_edge = rcv_nxt;
            snd_una = header.ack_num;
            snd_wnd = header.window;
            state = ESTABLISHED;
            was_connected = true;

            // rcv_nxt is set, so this ACK acknowledges their SYN
            if (auto errno = transmit(prepare_packet(ACK))) {
                abort(errno, true);
                wait_for_syn_ack.set(errno);
                return;
            }
            wait_for_syn_ack.set(0);
            poll_queue.notify(mask_locked()); // OUT: how a nonblocking connect learns it finished
            // TODO: data on a SYN-ACK is ignored (rare); the peer will retransmit it
        }
        // TODO: SYN without ACK is a simultaneous open; dropped until we can retransmit SYNs
    } else if (state == SYN_RECV) {
        if (header.rst) {
            if (seq_in_win(header.seq_num)) {
                // not even in accepted queue; just silently drop
                leave_syn_queue();
                abort(Syscall::ECONNREFUSED, false);
            }
            return;
        }
        if (header.syn && !header.ack && seq_eq(header.seq_num, rcv_nxt - 1)) {
            // they retransmitted their SYN, so our SYN-ACK was probably lost: resend it as-is
            transmit(prepare_packet_at(snd_una, SYN | ACK));
            return;
        }
        if (header.ack) {
            if (!ack_acceptable(header.ack_num)) {
                send_rst(header, packet->length(), info); // RST <SEQ=SEG.ACK>
                return;
            }

            StrongRef p{parent};
            if (p == nullptr) { // listener closed; nobody will ever accept us
                transmit(prepare_packet(RST));
                abort(Syscall::ECONNABORTED, false);
                return;
            }

            snd_una = header.ack_num;
            snd_wnd = header.window;
            state = ESTABLISHED;
            was_connected = true;

            // the final ACK of the handshake may already carry data; queue it before accept() can see us
            process_segment(packet, header, info);

            ((TcpSocketFile*)p.operator->())->enqueue_accept(StrongRef{self});
        }
    } else if (state == ESTABLISHED) {
        process_segment(packet, header, info);
    }
}

void TcpSocketFile::process_segment(UniqueRef<Packet> &packet, const TcpHeader &h, const Ipv4Info &info) {
    // 1. is any of it inside our receive window? (FIN counts as a sequence number; SYN can't be here legitimately)
    uint32_t seg_len = packet->length() + h.fin;
    uint32_t rcv_wnd = seq_lt(rcv_nxt, buf_right_edge) ? buf_right_edge - rcv_nxt : 0;
    bool acceptable;
    if (seg_len == 0) acceptable = rcv_wnd == 0 ? seq_eq(h.seq_num, rcv_nxt) : seq_in_win(h.seq_num);
    else acceptable = rcv_wnd != 0 && (seq_in_win(h.seq_num) || seq_in_win(h.seq_num + seg_len - 1));
    if (!acceptable) {
        // old retransmission or out of window: tell them where we are (unless it's a RST)
        if (!h.rst) transmit(prepare_packet(ACK));
        return;
    }

    // 2. RST (RFC 5961 3.2): exact match resets, anything else in the window gets a challenge ACK
    if (h.rst) {
        if (seq_eq(h.seq_num, rcv_nxt)) abort(Syscall::ECONNRESET, !child);
        else transmit(prepare_packet(ACK));
        return;
    }

    // 3. SYN on a synchronized connection (RFC 5961 4.2): challenge ACK
    if (h.syn) {
        transmit(prepare_packet(ACK));
        return;
    }

    // 4. every segment after the handshake must carry an ACK
    if (!h.ack) return;

    // 5. ACK
    if (seq_lt(snd_nxt, h.ack_num)) { // acknowledges something we never sent
        transmit(prepare_packet(ACK));
        return;
    }
    if (seq_lt(snd_una, h.ack_num)) {
        snd_una = h.ack_num;
        // TODO: free acknowledged bytes from the send buffer, restart the retransmit timer
    }
    // ack < snd_una is an old reordered ACK: ignore its ack and window, still take its data
    if (seq_le(snd_una, h.ack_num)) snd_wnd = h.window; // TODO: SND.WL1/WL2

    // TODO: URG

    // 6. data
    uint32_t len = packet->length();
    if (len == 0) return; // pure ACK: never ACK it (TODO: FIN without data, teardown)

    uint32_t seq = h.seq_num;
    if (seq_lt(seq, rcv_nxt)) { // front overlaps what we already have
        uint32_t dup = rcv_nxt - seq;
        if (dup >= len) { // all old: our ACK was probably lost
            transmit(prepare_packet(ACK));
            return;
        }
        packet->strip(dup);
        seq = rcv_nxt;
    }
    packet->truncate(buf_right_edge - seq); // nothing past the window

    if (seq_eq(seq, rcv_nxt)) {
        append_in_order(*packet.operator->());
        drain_ooo(); // may have just filled a gap
        has_data.trigger();
        poll_queue.notify(mask_locked());
    } else {
        queue_ooo(seq, packet); // past a gap: our ACK below is a duplicate ACK
    }

    // TODO: FIN (teardown)

    transmit(prepare_packet(ACK)); // immediately, for every data segment; TODO: delayed ACK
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
    // each queued segment pins a whole frame: charge frames, not bytes, against the buffer
    if ((uint64_t)(ooo_count + 1) * FRAME_SIZE > (uint64_t)buf_limit) return; // drop; the peer will retransmit

    OooSegment **at = &ooo_head;
    while (*at && seq_lt((*at)->seq, seq)) at = &(*at)->next;
    // same start and no longer than what we have: a duplicate
    if (*at && seq_eq((*at)->seq, seq) && (*at)->packet->length() >= packet->length()) return;

    *at = new OooSegment{*at, seq, packet}; // copying a UniqueRef takes ownership
    ooo_count += 1;
}

void TcpSocketFile::drain_ooo() {
    // overlaps are resolved here: trim each segment's front against rcv_nxt, drop it if nothing is left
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

// after the reader frees space: if the window would open by a worthwhile amount, tell the peer
void TcpSocketFile::maybe_send_window_update() {
    if (state != ESTABLISHED) return; // TODO: also CLOSE_WAIT etc. (teardown)

    uint32_t new_edge = rcv_nxt + std::min(rcv_free_space(), MAX_WIRE_WND);
    uint32_t thresh = std::min<uint32_t>(rcv_mss, buf_limit / 2); // same SWS rule as compute_rcv_wnd
    if (seq_lt(buf_right_edge, new_edge) && new_edge - buf_right_edge >= thresh) {
        transmit(prepare_packet(ACK));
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
    // SYN and FIN each occupy one sequence number
    uint32_t seq = snd_nxt;
    snd_nxt += data.size() + !!(flags & SYN) + !!(flags & FIN);
    return prepare_packet_at(seq, flags, data);
}

UniqueRef<Packet> TcpSocketFile::prepare_packet_at(uint32_t seq, uint8_t flags, const IoBuffer &data) {
    return build_segment(src_ip, src_port, dst_ip, dst_port, seq, rcv_nxt, flags, compute_rcv_wnd(), data);
}
}