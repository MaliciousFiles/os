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
constexpr uint64_t TIME_WAIT_MS = 60000; // 2MSL, fixed like Linux
constexpr uint64_t DELAYED_ACK_MS = 40;  // Linux's minimum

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
        if (fin_pending) co_return sent ? int64_t(sent) : Syscall::EPIPE;
        if (sent == len) co_return int64_t(sent);

        if (state == SYN_SENT || state == SYN_RECV) { // handshake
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
        if (rcv_fin || rd_shut) break; // EOF
        if (state == CLOSE || state == LISTEN) {
            if (got || was_connected) break; // EOF after a reported reset
            co_return Syscall::ENOTCONN;
        }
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
    if (!rcv_queue.empty() || rcv_fin || rd_shut) mask |= Poll::IN | Poll::RDNORM; // EOF is readable
    if (rcv_fin) mask |= Poll::RDHUP;
    if ((rcv_fin && fin_pending) || (state == CLOSE && was_connected)) mask |= Poll::HUP;

    if (state == LISTEN) {
        LockGuard g{aq_lock};
        if (aq_head != nullptr) mask |= Poll::IN | Poll::RDNORM;
    }
    if ((state == ESTABLISHED || state == CLOSE_WAIT) && !fin_pending
        && snd_free_space() >= (uint32_t)snd_limit / 3) {
        mask |= Poll::OUT | Poll::WRNORM;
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
    bound = true;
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
    accepting = true;
    return 0;
}

sync<int64_t> TcpSocketFile::accept(StrongRef<OpenFile> &out, SockAddr *peer, bool nonblock) {
    if (state != LISTEN) co_return Syscall::EINVAL;

    while (true) {
        LockGuard g{aq_lock};

        if (aq_head == nullptr) {
            if (state != LISTEN) co_return Syscall::EINVAL; // closed while waiting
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
// false: the listener was closed
bool TcpSocketFile::enqueue_accept(StrongRef<OpenFile> sock) {
    auto *s = (TcpSocketFile*)sock.operator->();

    LockGuard g{aq_lock};
    syn_queue_len -= 1;
    if (!accepting) return false;
    accept_queue_len += 1;

    if (aq_tail) aq_tail->aq_next = sock;
    else aq_head = sock;
    aq_tail = s;

    aq_push.trigger();
    // no mask_locked(): would invert lock order
    poll_queue.notify(Poll::IN | Poll::RDNORM);
    return true;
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
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return Syscall::EINVAL;

    LockGuard g{tcb_lock};
    if (state == CLOSE || state == LISTEN || state == SYN_SENT || state == SYN_RECV) return Syscall::ENOTCONN;

    if (how != SHUT_WR) {
        rd_shut = true;
        rcv_queue.clear();
        has_data.trigger();
        maybe_send_window_update();
    }
    if (how != SHUT_RD && (state == ESTABLISHED || state == CLOSE_WAIT)) start_close();
    poll_queue.notify(mask_locked());
    return 0;
}

// close() of the last fd
sync<void> TcpSocketFile::close_cleanup() {
    bool linger_on;
    int linger_s;
    {
        LockGuard g{options_lock};
        linger_on = options.linger.on;
        linger_s = options.linger.seconds;
    }

    LockGuard g{tcb_lock};
    orphaned = true;

    switch (state) {
        case CLOSE:
            release_binding();
            co_return;
        case LISTEN:
            close_listener();
            co_return;
        case SYN_SENT:
            finish(); // peer has no state: no RST
            co_return;
        case ESTABLISHED:
        case CLOSE_WAIT:
            // unread data, or SO_LINGER with 0 timeout: reset (RFC 2525)
            if (!rcv_queue.empty() || (linger_on && linger_s == 0)) {
                reset_and_finish();
                co_return;
            }
            start_close();
            break;
        case FIN_WAIT2:
            break;
        default:
            break; // already closing
    }

    if (state == FIN_WAIT2 && !close_due) { // now orphaned: don't wait forever for their FIN
        int linger2;
        {
            LockGuard g2{tcp_options_lock};
            linger2 = tcp_options.linger2;
        }
        close_due = rdtsc() + ms_to_tsc(1000 * (uint64_t)std::max(linger2, 0));
        arm_timer();
    }

    // SO_LINGER > 0: block until our FIN is acked, or reset on timeout
    if (linger_on && linger_s > 0) {
        linger_due = rdtsc() + ms_to_tsc(1000 * (uint64_t)linger_s);
        arm_timer();
        while (state != CLOSE && state != FIN_WAIT2 && state != TIME_WAIT) {
            co_await state_change.wait(tcb_lock);
            if (impl::current_thread_dead()) break;
            if (linger_due == 0) { // timed out
                if (state != CLOSE) reset_and_finish();
                break;
            }
        }
        linger_due = 0;
    }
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

void TcpSocketFile::abort(int64_t errno) {
    set_error(errno);
    finish();
}

// -> CLOSE: out of connections, timers off, everyone woken. port stays bound until close
void TcpSocketFile::finish() {
    state = CLOSE;
    {
        LockGuard g{connection_lock};
        connections.remove(four_hash());
    }
    rto_due = close_due = dack_due = ka_due = 0; // lazy cancel (linger_due belongs to close_cleanup)
    if (orphaned) release_binding();

    state_change.trigger();
    has_data.trigger();
    has_space.trigger();
    poll_queue.notify(mask_locked());
}

void TcpSocketFile::release_binding() {
    if (!bound) return;
    bound = false;
    LockGuard g{binding_lock};
    bindings.remove(bound_key);
}

void TcpSocketFile::reset_and_finish() {
    transmit(prepare_packet_at(snd_nxt, RST | ACK));
    finish();
}

// close()/SHUT_WR: FIN after the queued data
void TcpSocketFile::start_close() {
    if (fin_pending) return;
    fin_pending = true;
    state = state == CLOSE_WAIT ? LAST_ACK : FIN_WAIT1;
    state_change.trigger();
    poll_queue.notify(mask_locked());
    try_send();
}

// their FIN, in order
void TcpSocketFile::receive_fin() {
    rcv_nxt += 1;
    rcv_fin = true;
    if (state == ESTABLISHED) state = CLOSE_WAIT;
    else if (state == FIN_WAIT1) state = CLOSING; // simultaneous close
    else if (state == FIN_WAIT2) enter_time_wait();
    state_change.trigger();
    has_data.trigger();
    poll_queue.notify(mask_locked());
}

void TcpSocketFile::enter_time_wait() {
    state = TIME_WAIT;
    rto_due = 0;
    close_due = rdtsc() + ms_to_tsc(TIME_WAIT_MS);
    arm_timer();
    state_change.trigger();
}

// listener's last fd: RST the children nobody will accept
void TcpSocketFile::close_listener() {
    {
        LockGuard g{listening_lock};
        listening.remove(two_hash());
    }
    state = CLOSE;

    StrongRef<OpenFile> head;
    {
        LockGuard g{aq_lock};
        head = aq_head;
        aq_head = nullptr;
        aq_tail = nullptr;
        accept_queue_len = 0;
        accepting = false;
        aq_push.trigger(); // blocked accept()s see state != LISTEN
    }
    while (head != nullptr) {
        auto *c = (TcpSocketFile*)head.operator->();
        LockGuard g{c->tcb_lock}; // lock order: listener -> child
        StrongRef<OpenFile> next = c->aq_next;
        c->aq_next = nullptr;
        c->orphaned = true;
        if (c->state != CLOSE) c->reset_and_finish();
        head = next;
    }

    release_binding();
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
                abort(Syscall::ECONNREFUSED);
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
            last_rcv = rdtsc();
            ka_rearm(last_rcv);
            cwnd = initial_cwnd();

            if (auto errno = transmit(prepare_packet(ACK))) {
                abort(errno);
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
                abort(Syscall::ECONNREFUSED);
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
                abort(Syscall::ECONNABORTED);
                return;
            }

            snd_una = header.ack_num;
            snd_wnd = header.window;
            ack_advanced();
            state = ESTABLISHED;
            was_connected = true;
            last_rcv = rdtsc();
            ka_rearm(last_rcv);
            cwnd = initial_cwnd();
            state_change.trigger();

            // final ACK may carry data
            process_segment(packet, header, info);

            if (!((TcpSocketFile*)p.operator->())->enqueue_accept(StrongRef{self})) {
                orphaned = true; // listener closed: nobody will accept us
                reset_and_finish();
            }
        }
    } else if (state != CLOSE) { // ESTABLISHED and the closing states
        process_segment(packet, header, info);
    }
}

void TcpSocketFile::process_segment(UniqueRef<Packet> &packet, const TcpHeader &h, const Ipv4Info &info) {
    last_rcv = rdtsc(); // anything from the peer means it's alive
    ka_probes = 0;

    // 1. acceptability
    uint32_t seg_len = packet->length() + h.fin;
    uint32_t rcv_wnd = seq_lt(rcv_nxt, buf_right_edge) ? buf_right_edge - rcv_nxt : 0;
    bool acceptable;
    if (seg_len == 0) acceptable = rcv_wnd == 0 ? seq_eq(h.seq_num, rcv_nxt) : seq_in_win(h.seq_num);
    else acceptable = rcv_wnd != 0 && (seq_in_win(h.seq_num) || seq_in_win(h.seq_num + seg_len - 1));
    if (!acceptable) {
        if (!h.rst) transmit(prepare_packet(ACK));
        if (state == TIME_WAIT && h.fin) { // retransmitted FIN: our ACK was lost
            close_due = rdtsc() + ms_to_tsc(TIME_WAIT_MS);
            arm_timer();
        }
        return;
    }

    // 2. RST (RFC 5961): exact = reset, else challenge ACK
    if (h.rst) {
        if (!seq_eq(h.seq_num, rcv_nxt)) transmit(prepare_packet(ACK));
        else if (state == CLOSING || state == LAST_ACK || state == TIME_WAIT) finish(); // we were done sending
        else abort(Syscall::ECONNRESET);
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
    if (seq_lt(snd_max, h.ack_num)) { // acks unsent data
        transmit(prepare_packet(ACK));
        return;
    }
    bool advanced = seq_lt(snd_una, h.ack_num);
    if (advanced) {
        uint32_t acked = h.ack_num - snd_una;
        snd_queue.discard(std::min<uint64_t>(acked, snd_queue.size())); // FIN has no byte
        snd_una = h.ack_num;
        if (seq_lt(snd_nxt, snd_una)) { // originals got through after an RTO rewind
            snd_nxt = snd_una;
            if (fin_ever && snd_nxt == snd_max) fin_sent = true;
        }
        ack_advanced();
        cc_on_ack(acked);
        has_space.trigger();
        poll_queue.notify(mask_locked());

        if (fin_ever && snd_una == snd_max) { // our FIN is acked
            if (state == FIN_WAIT1) {
                state = FIN_WAIT2;
                if (orphaned) {
                    int linger2;
                    {
                        LockGuard g{tcp_options_lock};
                        linger2 = tcp_options.linger2;
                    }
                    close_due = rdtsc() + ms_to_tsc(1000 * (uint64_t)std::max(linger2, 0));
                    arm_timer();
                }
                state_change.trigger();
            } else if (state == CLOSING) {
                enter_time_wait();
            } else if (state == LAST_ACK) {
                finish();
                return;
            }
        }
    }
    if (state == TIME_WAIT) return; // nothing new can arrive
    // RFC 5681 duplicate ACK: nothing new, data outstanding, same window
    if (!advanced && h.ack_num == snd_una && snd_una != snd_max && packet->length() == 0 && !h.fin
        && h.window == snd_wnd) {
        cc_on_dupack();
    }
    if (seq_le(snd_una, h.ack_num)) {
        snd_wnd = h.window; // TODO: SND.WL1/WL2
        if (snd_wnd == 0) rto_retries = 0; // answered a zero-window probe: peer's alive
    }
    try_send(); // window may have opened / Nagle released

    // TODO: URG

    // 6. data, 7. FIN
    uint32_t len = packet->length();
    bool fin = h.fin;
    if (len == 0 && !fin) return; // never ACK a pure ACK
    if (rcv_fin) return;          // they already finished

    if (len > 0 && orphaned) { // nobody will read it (RFC 2525)
        reset_and_finish();
        return;
    }

    uint32_t seq = h.seq_num;
    if (seq_lt(seq, rcv_nxt)) {
        uint32_t dup = rcv_nxt - seq;
        if (dup >= len + fin) { // all old
            transmit(prepare_packet(ACK));
            return;
        }
        packet->strip(std::min(dup, len));
        seq = rcv_nxt;
    }
    uint32_t room = buf_right_edge - seq;
    if (packet->length() >= room) { // past the window: cut, FIN included
        packet->truncate(room);
        fin = false;
    }

    if (!seq_eq(seq, rcv_nxt)) {
        queue_ooo(seq, packet, fin);
        transmit(prepare_packet(ACK)); // dup ACK: never delayed
        return;
    }

    uint32_t before = rcv_nxt;
    append_in_order(*packet.operator->());
    bool filled = false;
    if (fin) receive_fin();
    else filled = drain_ooo();
    unacked_bytes += rcv_nxt - before;
    has_data.trigger();
    poll_queue.notify(mask_locked());

    // RFC 5681: ACK at least every second full segment; gaps filled and FINs right away
    if (fin || filled || unacked_bytes >= 2 * rcv_mss) {
        transmit(prepare_packet(ACK));
    } else if (!dack_due) {
        dack_due = rdtsc() + ms_to_tsc(DELAYED_ACK_MS);
        arm_timer();
    }
}

void TcpSocketFile::append_in_order(Packet &packet) {
    if (rd_shut) { // SHUT_RD: ack and discard
        rcv_nxt += packet.length();
        return;
    }
    const uint8_t *src = packet.data();
    uint64_t n = rcv_queue.append(packet.length(), [&src](char *dst, uint64_t count) {
        memcpy(dst, src, count);
        src += count;
    });
    rcv_nxt += n;
}

void TcpSocketFile::queue_ooo(uint32_t seq, UniqueRef<Packet> &packet, bool fin) {
    // charge whole frames
    if ((uint64_t)(ooo_count + 1) * FRAME_SIZE > (uint64_t)buf_limit) return;

    OooSegment **at = &ooo_head;
    while (*at && seq_lt((*at)->seq, seq)) at = &(*at)->next;
    // duplicate
    if (*at && seq_eq((*at)->seq, seq) && (*at)->packet->length() >= packet->length()) return;

    *at = new OooSegment{*at, seq, packet, fin}; // takes ownership
    ooo_count += 1;
}

// true if it delivered anything
bool TcpSocketFile::drain_ooo() {
    bool delivered = false;
    // overlaps resolved here
    while (ooo_head && seq_le(ooo_head->seq, rcv_nxt)) {
        auto *s = ooo_head;
        ooo_head = s->next;
        ooo_count -= 1;

        uint32_t dup = rcv_nxt - s->seq;
        uint32_t len = s->packet->length();
        if (dup < len) {
            s->packet->strip(dup);
            append_in_order(*s->packet.operator->());
        }
        bool fin = s->fin && dup <= len;
        delete s;
        delivered = true;
        if (fin) {
            receive_fin();
            break; // nothing comes after a FIN
        }
    }
    return delivered;
}

// window update after a read
void TcpSocketFile::maybe_send_window_update() {
    if (rcv_fin || (state != ESTABLISHED && state != FIN_WAIT1 && state != FIN_WAIT2)) return;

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

    // RFC 5681 4.1: idle longer than an RTO, don't burst the old cwnd
    if (snd_una == snd_max && last_send && rdtsc() - last_send > rto) cwnd = std::min(cwnd, initial_cwnd());

    while (true) {
        uint32_t in_flight = data_in_flight();
        uint64_t unsent = snd_queue.size() - in_flight;
        if (unsent == 0) {
            if (fin_pending && !fin_sent) { // nothing left to carry it: bare FIN
                fin_sent = fin_ever = true;
                transmit(prepare_packet(ACK | FIN));
            }
            break;
        }
        uint32_t wnd = std::min(snd_wnd, cwnd);
        uint32_t room = wnd > in_flight ? wnd - in_flight : 0;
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

        // not enough data for a full segment (closing flushes)
        if (unsent < snd_mss && !fin_pending) {
            if (cork) break;
            if (!nodelay && in_flight > 0) break; // Nagle
        }

        bool last = n == unsent;
        bool fin = last && fin_pending;
        if (fin) fin_sent = fin_ever = true;
        transmit(prepare_packet(ACK | (last ? PSH : 0) | (fin ? FIN : 0), queue_payload(in_flight, n)));
        if (fin) break;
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
    rto_due = snd_una == snd_max ? 0 : now + rto; // stop, or restart (lazy)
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
    if (close_due && close_due <= now) finish(); // TIME_WAIT over / orphaned FIN_WAIT2 gave up
    if (linger_due && linger_due <= now) {
        linger_due = 0; // close_cleanup sees the timeout
        state_change.trigger();
    }
    if (dack_due && dack_due <= now) {
        dack_due = 0;
        if (state != CLOSE) transmit(prepare_packet(ACK));
    }
    if (ka_due && ka_due <= now) on_keepalive(now);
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
        abort(Syscall::ETIMEDOUT);
        return;
    }
    rto_retries += 1;
    rto = std::min(rto * 2, rto_max());

    if (state == SYN_SENT) {
        transmit(prepare_packet_at(snd_una, SYN, {}, rcv_mss));
    } else if (state == SYN_RECV) {
        transmit(prepare_packet_at(snd_una, SYN | ACK, {}, rcv_mss));
    } else if (state == ESTABLISHED || state == CLOSE_WAIT || state == FIN_WAIT1
               || state == CLOSING || state == LAST_ACK) {
        if (snd_una != snd_max) { // RFC 5681: one segment, slow start again from snd_una
            ssthresh = std::max((snd_max - snd_una) / 2, 2 * snd_mss);
            cwnd = snd_mss;
            bytes_acked = dupacks = 0;
            in_recovery = false;
            recover = snd_max;
            snd_nxt = snd_una;
            fin_sent = false;
            try_send();
        } else if (!snd_queue.empty()) { // zero-window probe: 1 byte past the window
            transmit(prepare_packet(ACK, queue_payload(0, 1)));
        } else {
            return;
        }
    } else {
        return;
    }
    rto_due = now + rto;
}

// snd_una advanced by acked
void TcpSocketFile::cc_on_ack(uint32_t acked) {
    dupacks = 0;
    if (in_recovery) {
        if (seq_ge(snd_una, recover)) { // full ACK: done
            in_recovery = false;
            cwnd = ssthresh;
        } else { // partial ACK (RFC 6582): another hole in this window
            retransmit_head();
            cwnd = cwnd > acked ? cwnd - acked : 0;
            if (acked >= snd_mss) cwnd += snd_mss;
        }
        return;
    }
    if (cwnd < ssthresh) {
        cwnd += std::min(acked, snd_mss); // slow start
    } else if ((bytes_acked += acked) >= cwnd) { // congestion avoidance
        bytes_acked -= cwnd;
        cwnd += snd_mss;
    }
}

void TcpSocketFile::cc_on_dupack() {
    dupacks += 1;
    if (in_recovery) { // each dup ACK: a segment left the network
        cwnd += snd_mss;
        try_send();
    } else if (dupacks == 3 && seq_lt(recover, snd_una)) { // fast retransmit
        ssthresh = std::max((snd_max - snd_una) / 2, 2 * snd_mss);
        recover = snd_max;
        in_recovery = true;
        retransmit_head();
        cwnd = ssthresh + 3 * snd_mss;
    }
}

// resend the segment at snd_una, without moving snd_nxt
void TcpSocketFile::retransmit_head() {
    uint32_t sent = snd_max - snd_una - (fin_ever ? 1 : 0); // bytes sent at least once
    uint32_t n = std::min(snd_mss, sent);
    bool fin = fin_ever && n == sent;
    transmit(prepare_packet_at(snd_una, ACK | (fin ? FIN : 0), queue_payload(0, n)));
}

// SO_KEEPALIVE / TCP_KEEPIDLE / TCP_KEEPINTVL changed
void TcpSocketFile::keepalive_changed() {
    LockGuard g{tcb_lock};
    if (ka_state()) ka_rearm(last_rcv);
}

// ka_due = from + idle, or off
void TcpSocketFile::ka_rearm(uint64_t from) {
    bool on;
    {
        LockGuard g{options_lock};
        on = options.keepalive;
    }
    int idle;
    {
        LockGuard g{tcp_options_lock};
        idle = tcp_options.keepidle;
    }
    ka_due = on ? from + ms_to_tsc(1000 * (uint64_t)std::max(idle, 1)) : 0;
    arm_timer(); // may move earlier
}

void TcpSocketFile::on_keepalive(uint64_t now) {
    ka_due = 0;
    if (!ka_state()) return;

    bool on;
    {
        LockGuard g{options_lock};
        on = options.keepalive;
    }
    if (!on) return;
    uint64_t idle, intvl;
    int cnt;
    {
        LockGuard g{tcp_options_lock};
        idle = ms_to_tsc(1000 * (uint64_t)std::max(tcp_options.keepidle, 1));
        intvl = ms_to_tsc(1000 * (uint64_t)std::max(tcp_options.keepintvl, 1));
        cnt = tcp_options.keepcnt;
    }

    if (snd_una != snd_max) { // in flight: the RTO timer watches the peer
        ka_due = now + idle;
        return;
    }
    if (now - last_rcv < idle) { // traffic since: wait out the rest
        ka_due = last_rcv + idle;
        return;
    }
    if (ka_probes >= (uint32_t)std::max(cnt, 1)) {
        abort(Syscall::ETIMEDOUT);
        return;
    }
    // an already-acked seq: a live peer must answer with an ACK
    transmit(prepare_packet_at(snd_una - 1, ACK));
    ka_probes += 1;
    ka_due = now + intvl;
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
    bool fresh = seq_ge(seq, snd_max); // not a go-back-N resend
    if (seq_lt(snd_max, snd_nxt)) snd_max = snd_nxt;

    if (snd_nxt != seq) { // uses sequence space: time it, make sure it's retransmitted
        uint64_t now = rdtsc();
        if (!rtt_timing && fresh) {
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
    // carries rcv_nxt: counts as the delayed ACK
    unacked_bytes = 0;
    dack_due = 0;
    if (payload != nullptr && payload->length()) last_send = rdtsc();
    return build_segment(src_ip, src_port, dst_ip, dst_port, seq, rcv_nxt, flags, compute_rcv_wnd(), payload, mss);
}
}