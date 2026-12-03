#pragma once

#include <cstdint>

#include "netsock.h"
#include "net/ipv4.h"
#include "lib/shared.h"
#include "net/packet.h"
#include "net/socket.h"
#include "net/netif.h"
#include "net/byte_queue.h"
#include "async/event.h"
#include "async/async.h"
#include "machine/machine.h"
#include "system_main.h"
#include "machine/random.h"

namespace Net {
#pragma pack(push, 1)
struct TcpHeader {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    // bitfields are LSB-first
    uint8_t reserved : 4; // should be zeroed for now
    uint8_t data_off : 4;
    bool fin : 1;
    bool syn : 1;
    bool rst : 1;
    bool psh : 1;
    bool ack : 1;
    bool urg : 1;
    bool ece : 1;
    bool cwr : 1;
    uint16_t window;
    uint16_t checksum;
    uint16_t urg_ptr;
    // options
};
#pragma pack(pop)
static_assert(sizeof(TcpHeader) == 20);

class TcpSocketFile final : public NetSockFile {
public:
    struct TcpInfo {
        uint8_t tcpi_state, tcpi_ca_state, tcpi_retransmits, tcpi_probes;
        uint8_t tcpi_backoff, tcpi_options, tcpi_wscale, tcpi_flags;
        uint32_t tcpi_rto, tcpi_ato, tcpi_snd_mss, tcpi_rcv_mss;
        uint32_t tcpi_unacked, tcpi_sacked, tcpi_lost, tcpi_retrans, tcpi_fackets;
        uint32_t tcpi_last_data_sent, tcpi_last_ack_sent, tcpi_last_data_recv, tcpi_last_ack_recv;
        uint32_t tcpi_pmtu, tcpi_rcv_ssthresh, tcpi_rtt, tcpi_rttvar;
        uint32_t tcpi_snd_ssthresh, tcpi_snd_cwnd, tcpi_advmss, tcpi_reordering;
        uint32_t tcpi_rcv_rtt, tcpi_rcv_space, tcpi_total_retrans;
    };
    static_assert(sizeof(TcpInfo) == 104);

    struct TwoHash {
        Ipv4Addr src_ip; uint16_t src_port;
        [[nodiscard]] static uint64_t hash(TwoHash th) { // 1:1
            return ((uint64_t)th.src_ip << 16) | th.src_port;
        }
        bool operator==(const TwoHash &o) const { return src_ip == o.src_ip && src_port == o.src_port; }
    };
    struct FourHash {
        Ipv4Addr src_ip; uint16_t src_port; Ipv4Addr dst_ip; uint16_t dst_port;
        [[nodiscard]] static uint64_t hash(FourHash fh) { // not 1:1
            uint64_t a = ((uint64_t)fh.src_ip << 32) | fh.dst_ip;
            uint64_t b = ((uint64_t)fh.src_port << 16) | fh.dst_port;

            // Mix the 32-bit part into the 64-bit part using golden ratio constants
            uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ULL);

            // SplitMix64 finalizer for strong avalanche across all 64 bits
            h ^= h >> 30;
            h *= 0xbf58476d1ce4e5b9ULL;
            h ^= h >> 27;
            h *= 0x94d049bb133111ebULL;
            h ^= h >> 31;

            return h;
        }
        bool operator==(const FourHash &o) const {
            return src_ip == o.src_ip && src_port == o.src_port && dst_ip == o.dst_ip && dst_port == o.dst_port;
        }
    };
private:
    struct SegOptions { uint16_t mss = 0; int8_t wscale = -1; };
    enum State { ESTABLISHED, SYN_SENT, SYN_RECV, FIN_WAIT1, FIN_WAIT2, TIME_WAIT, CLOSE, CLOSE_WAIT, LAST_ACK, LISTEN, CLOSING };

    State state = CLOSE;

    bool child = false; // outlives parent
    WeakRef<OpenFile> parent{}; // our listener
    bool explicit_bind = false;
    TwoHash explicit_key{};
    uint64_t connection_epoch = 0;
    UniqueRef<Packet> syn_payload{};
    TcpHeader syn_header{};
    Ipv4Info syn_info{};

    Ipv4Addr src_ip = 0;
    uint16_t src_port = 0;

    Ipv4Addr dst_ip = 0;
    uint16_t dst_port = 0;

    // key in bindings (src_ip may be narrowed later)
    TwoHash bound_key{};
    bool bound = false; // in bindings
    StrongRef<OpenFile> bind_next{}, listen_next{};
    bool bind_listening = false; // binding_lock
    bool bind_inactive = false;  // CLOSE/TIME_WAIT, binding_lock
    bool address_only = false;   // bind(ip, 0), IP_BIND_ADDRESS_NO_PORT
    bool binding_conflict(uint16_t port, Ipv4Addr ip, bool listening);
    void unlink_listener();

    // teardown
    bool fin_pending = false; // close()/SHUT_WR: FIN goes after the queued data
    bool fin_sent = false;    // FIN in [snd_una, snd_nxt)
    bool fin_ever = false;    // FIN sent at least once (at snd_max - 1)
    bool rcv_fin = false;     // their FIN arrived (in order)
    bool rd_shut = false;     // SHUT_RD: discard incoming data
    bool orphaned = false;    // no fds left

    static bool seq_eq(uint32_t a, uint32_t b) { return a == b; }
    static bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
    static bool seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
    static bool seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

    // guards state, seq vars, send/receive sides
    SpinLock tcb_lock{};

    uint32_t snd_una = 0; // oldest unacknowledged sequence number
    uint32_t snd_nxt = 0; // next sequence number to send
    uint32_t snd_wnd = 0; // peer's advertised window
    uint32_t snd_wl1 = 0, snd_wl2 = 0;
    uint32_t rcv_nxt = 0; // next sequence number we expect
    uint8_t rcv_scale = 7, snd_scale = 0; // up to 4 MiB receive buffers
    bool scale_offered = false, scale_enabled = false, peer_syn_seen = false;

    bool snd_urgent = false;
    uint32_t snd_urg_end = 0; // BSD/Linux: pointer is one byte past the urgent byte
    bool urg_valid = false, urg_ready = false, urg_consumed = false;
    uint32_t urg_seq = 0, read_seq = 0;
    uint8_t urg_byte = 0;
    struct UrgSkip { uint32_t seq; UrgSkip *next; };
    UrgSkip *urg_skips = nullptr; // bytes already consumed through MSG_OOB
    uint32_t urg_skip_count = 0;
    void clear_urgent();
    void note_urgent(const TcpHeader &h);
    void capture_urgent(Packet &packet, uint32_t seq);
    bool oob_inline();
    uint64_t normal_available();
    uint64_t read_normal(IoBuffer &data, uint64_t at, uint64_t n, bool peek, bool &boundary);
    void negotiate_scale(const SegOptions &opts);

    // congestion control (NewReno, RFC 5681/6582), bytes
    uint32_t snd_max = 0;       // highest snd_nxt sent; RTO rewinds snd_nxt to snd_una
    uint32_t cwnd = 0;
    uint32_t ssthresh = ~0u;
    uint32_t bytes_acked = 0;   // congestion avoidance: +1 MSS per cwnd acked
    uint32_t dupacks = 0;
    bool in_recovery = false;
    uint32_t recover = 0;       // snd_max when recovery / the last RTO started
    uint64_t last_send = 0;     // restart after idle
    uint32_t initial_cwnd() const { return 10 * snd_mss; } // RFC 6928

    void init_iss() { snd_una = snd_nxt = snd_max = recover = (uint32_t)random(); }

    // RCV.NXT <= seq < RCV.NXT + RCV.WND
    bool seq_in_win(uint32_t seq) const { return seq_ge(seq, rcv_nxt) && seq_lt(seq, buf_right_edge); }
    // SND.UNA < ack <= highest sequence sent
    bool ack_acceptable(uint32_t ack) const { return seq_lt(snd_una, ack) && seq_le(ack, snd_max); }

    Event state_change{}; // any state transition

    // retransmission (RFC 6298); times in TSC ticks
    static uint64_t ms_to_tsc(uint64_t ms) { return ms * Sys::tsc_hz / 1000; }
    uint64_t rto = ms_to_tsc(1000);
    uint64_t srtt = 0, rttvar = 0;
    bool has_rtt = false;
    bool rtt_timing = false; // timing one segment: acked once ack >= rtt_seq
    uint32_t rtt_seq = 0;
    uint64_t rtt_start = 0;
    uint64_t rto_due = 0;    // 0 = off
    uint64_t close_due = 0;  // TIME_WAIT, orphaned FIN_WAIT2
    uint64_t linger_due = 0; // SO_LINGER timeout; set to 0 when it fires
    uint64_t dack_due = 0;   // delayed ACK
    uint64_t ka_due = 0;     // keepalive
    uint64_t wait_due = 0;
    uint64_t defer_due = 0;
    bool defer_acked = false;
    uint32_t total_retrans = 0;

    struct TimedWait {
        TcpSocketFile &sock;
        TimedWait *next = nullptr;
        uint64_t due = 0;
        TimedWait(TcpSocketFile &s, bool sending);
        ~TimedWait();
        [[nodiscard]] bool expired() const { return due && rdtsc() >= due; }
    };
    TimedWait *waiters = nullptr;
    void update_wait_due(); // tcb_lock held

    uint32_t unacked_bytes = 0; // in-order bytes received since our last ACK
    uint64_t last_rcv = 0;      // last segment from the peer
    uint32_t ka_probes = 0;
    uint32_t rto_retries = 0;
    uint64_t rto_first = 0; // first send of the data being retried (TCP_USER_TIMEOUT)

    // one kernel timer per socket, lazily rearmed to the earliest *_due
    struct TcpTimer final : impl::TimerNode {
        TcpSocketFile *sock = nullptr;
        void fire() override;
    } timer_node{};
    bool timer_pending = false;     // queued, or fired and run_timer not done yet
    uint64_t timer_at = 0;          // where it's queued
    StrongRef<OpenFile> timer_ref{}; // keeps us alive while pending
    static async<void> run_timer(StrongRef<OpenFile> ref);

    static constexpr uint16_t DEFAULT_MSS = 536;
    uint32_t rcv_mss = DEFAULT_MSS; // ours, advertised
    uint32_t snd_mss = DEFAULT_MSS; // min(peer's, ours)
    uint32_t peer_mss = DEFAULT_MSS;

    // MTU - IPv4 - TCP headers
    uint16_t route_mss() {
        if (!cur_route.netif) return DEFAULT_MSS;
        uint32_t mtu = std::min<uint32_t>(cur_route.netif->mtu, 65535);
        uint32_t mss = mtu > 40 ? mtu - 40 : 1;
        LockGuard g{tcp_options_lock};
        return tcp_options.maxseg ? std::min<uint32_t>(mss, tcp_options.maxseg) : mss;
    }

    uint32_t payload_mss(); // peer MSS, route MTU, IP options, packet capacity

    // 0 = absent
    static bool parse_options(const uint8_t *p, uint32_t len, SegOptions &out);

    // listener side, aq_lock
    uint32_t backlog_length = 0;
    bool accepting = false; // listen() until close
    uint32_t syn_queue_len = 0;    // children in SYN_RECV
    uint32_t accept_queue_len = 0; // established children waiting for accept()
    SpinLock aq_lock{};
    StrongRef<OpenFile> aq_head{}; // owning chain via aq_next
    TcpSocketFile *aq_tail = nullptr;
    Event aq_push{};

    // child side
    StrongRef<OpenFile> aq_next{};

    // receive side
    static constexpr uint64_t MAX_RCVBUF = 4 * 1024 * 1024;
    static constexpr uint32_t MAX_WIRE_WND = 65535; // no window scaling yet
    ByteQueue rcv_queue{MAX_RCVBUF}; // limit is buf_limit
    int buf_limit = 0;
    uint32_t buf_right_edge = 0; // last advertised RCV.NXT + RCV.WND
    Event has_data{};

    // out-of-order, sorted by seq
    struct OooSegment { OooSegment *next; uint32_t seq; UniqueRef<Packet> packet; bool fin; };
    OooSegment *ooo_head = nullptr;
    uint32_t ooo_count = 0;

    // send side
    static constexpr uint64_t MAX_SNDBUF = 4 * 1024 * 1024;
    ByteQueue snd_queue{MAX_SNDBUF}; // starts at snd_una
    int snd_limit = 0;
    Event has_space{}; // also: handshake done

    bool was_connected = false;

    Route cur_route{};

    [[nodiscard]] TwoHash two_hash() const { return {src_ip, src_port}; }
    [[nodiscard]] FourHash four_hash() const { return {src_ip, src_port, dst_ip, dst_port}; }

    TcpSocketFile() : NetSockFile(SOCK_STREAM, PROTO_TCP) {
        timer_node.sock = this;
        buf_limit = std::min<int>(options.rcvbuf, MAX_RCVBUF);
        snd_limit = std::min<int>(options.sndbuf, MAX_SNDBUF);
    }

    void adjust_rcvbuf(int rcvbuf) {
        LockGuard g{tcb_lock};
        buf_limit = std::min<int>(rcvbuf, MAX_RCVBUF);
    }

    void adjust_sndbuf(int sndbuf) {
        LockGuard g{tcb_lock};
        snd_limit = std::min<int>(sndbuf, MAX_SNDBUF);
        has_space.trigger();
    }

    // caller holds tcb_lock
    uint32_t snd_free_space() const {
        uint64_t used = snd_queue.size();
        return (uint64_t)snd_limit > used ? snd_limit - used : 0;
    }

    // caller holds tcb_lock
    uint32_t rcv_free_space() const {
        uint64_t used = rcv_queue.size();
        return (uint64_t)buf_limit > used ? buf_limit - used : 0;
    }

    // caller holds tcb_lock
    uint16_t compute_rcv_wnd(bool syn = false) {
        uint32_t free_space = rcv_free_space();
        {
            LockGuard g{tcp_options_lock};
            if (tcp_options.window_clamp) free_space = std::min<uint32_t>(free_space, std::max(tcp_options.window_clamp, 1152));
        }

        // don't open the window for tiny increments
        uint32_t sws_thresh = std::min<uint32_t>(rcv_mss, buf_limit / 2);
        if (free_space < sws_thresh) free_space = 0;

        // never move the right edge backward
        uint32_t old_wnd = ((int32_t)(buf_right_edge - rcv_nxt) > 0) ? (buf_right_edge - rcv_nxt) : 0;
        uint8_t shift = !syn && scale_enabled ? rcv_scale : 0;
        uint32_t wnd = std::min(std::max(free_space, old_wnd), MAX_WIRE_WND << shift);
        auto wire_wnd = uint16_t(wnd >> shift);
        buf_right_edge = rcv_nxt + (uint32_t(wire_wnd) << shift); // scaling can round down < one quantum

        return wire_wnd;
    }

    int64_t transmit(UniqueRef<Packet> packet);

    // only way to create one: sets self
    static StrongRef<OpenFile> make_socket(TcpSocketFile *&out) {
        out = new TcpSocketFile{};
        StrongRef ref{(OpenFile*)out};
        out->self = WeakRef{ref};
        return ref;
    }

    bool enqueue_accept(StrongRef<OpenFile> sock);
    void leave_syn_queue();

    int64_t bind_locked(const SockAddr &addr, bool allocate_port = false);
    int64_t send_syn_ack(const Route &r, const TcpHeader &header, const SegOptions &opts, const Ipv4Info &info,
                         UniqueRef<Packet> &packet);
    void save_syn_payload(UniqueRef<Packet> &packet, const TcpHeader &header, const Ipv4Info &info);
    void deliver_syn_payload();
    void establish();
    void disconnect();
    void abort(int64_t errno); // caller holds tcb_lock

    enum Flags : uint8_t { CWR = 1, ECE = 2, URG = 4, ACK = 8, PSH = 16, RST = 32, SYN = 64, FIN = 128 };
    // caller holds tcb_lock
    // - prepare_packet advances snd_nxt; _at doesn't (resends)
    // - payload: packet holding the data, header gets prepended
    // - mss != 0: add MSS option
    UniqueRef<Packet> prepare_packet(uint8_t flags, UniqueRef<Packet> payload = {}, uint16_t mss = 0);
    UniqueRef<Packet> prepare_packet_at(uint32_t seq, uint8_t flags, UniqueRef<Packet> payload = {}, uint16_t mss = 0);
    static UniqueRef<Packet> build_segment(Ipv4Addr src_ip, uint16_t src_port, Ipv4Addr dst_ip, uint16_t dst_port,
                                           uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                                           UniqueRef<Packet> payload = {}, uint16_t mss = 0, int wscale = -1,
                                           uint16_t urg_ptr = 0);
    static void send_rst(const TcpHeader &h, uint32_t data_len, const Ipv4Info &info);

    void handle_packet(UniqueRef<Packet> packet, TcpHeader header, const SegOptions &opts, const Ipv4Info &info);

    // caller holds tcb_lock
    void process_segment(UniqueRef<Packet> &packet, const TcpHeader &header, const Ipv4Info &info);
    void append_in_order(Packet &packet);
    void queue_ooo(uint32_t seq, UniqueRef<Packet> &packet, bool fin);
    bool drain_ooo();
    void maybe_send_window_update();
    void try_send(bool flush = false);
    UniqueRef<Packet> queue_payload(uint32_t offset, uint32_t n);
    void ack_advanced();
    void rtt_sample(uint64_t r);
    uint64_t rto_max();
    uint64_t next_due() const {
        const uint64_t dues[] = {rto_due, close_due, linger_due, dack_due, ka_due, wait_due, defer_due};
        uint64_t due = 0;
        for (uint64_t d : dues) if (d && (!due || d < due)) due = d;
        return due;
    }
    bool ka_state() const { return state == ESTABLISHED || state == CLOSE_WAIT || state == FIN_WAIT1 || state == FIN_WAIT2; }
    void keepalive_changed();
    void ka_rearm(uint64_t from);
    void on_keepalive(uint64_t now);
    // bytes of snd_queue in flight (snd_nxt - snd_una minus an unacked FIN)
    uint32_t data_in_flight() const {
        uint32_t flight = snd_nxt - snd_una;
        return flight - (fin_sent && flight ? 1 : 0);
    }
    void start_close();
    void receive_fin();
    void enter_time_wait();
    void reset_and_finish();
    void close_listener(bool preserve_binding = false);
    void release_binding();
    void finish();
    void arm_timer();
    void on_timer();
    void on_rto(uint64_t now);
    void cc_on_ack(uint32_t acked);
    void cc_on_dupack();
    void retransmit_head();
    bool complete_passive_open();
    uint32_t unsent_bytes() const { return snd_queue.size() - data_in_flight(); }
    uint32_t send_room();
    uint32_t read_lowat();
    int64_t get_tcp_info(uint8_t *value, uint32_t &len);
    uint32_t mask_locked();
public:
    ~TcpSocketFile() override {
        clear_urgent();
        while (ooo_head) {
            auto *next = ooo_head->next;
            delete ooo_head;
            ooo_head = next;
        }
    }

    static void tcp_handler(UniqueRef<Packet> packet, const Ipv4Info &info);

    static int64_t create(int type, int protocol, StrongRef<OpenFile> &out) {
        if (type != SOCK_STREAM) return Syscall::EPROTONOSUPPORT;
        if (protocol != 0 && protocol != PROTO_TCP) return Syscall::EPROTONOSUPPORT; // 0 defaults to normal TCP

        TcpSocketFile *sock;
        out = make_socket(sock);
        return 0;
    }

    sync<int64_t> sendto(const IoBuffer &data, uint64_t len, int flags, const SockAddr *dest) override;
    sync<int64_t> recvfrom(IoBuffer &data, uint64_t len, int flags, SockAddr *src) override;

    uint32_t poll_mask() override;

    sync<int64_t> bind(const SockAddr &addr) override;

    int64_t listen(int backlog) override;

    sync<int64_t> accept(StrongRef<OpenFile> &out, SockAddr *peer, bool nonblock) override;

    sync<int64_t> connect(const SockAddr &addr, bool nonblock) override;

    int64_t shutdown(int how) override;

    int64_t getsockname(SockAddr &out) override;

    int64_t getpeername(SockAddr &out) override;

    sync<void> close_cleanup() override;

protected:
    struct TcpOptions {
        // Linux defaults
        int nodelay = 0;
        int maxseg = 0;
        int cork = 0;
        int keepidle = 7200; // s
        int keepintvl = 75;  // s
        int keepcnt = 9;
        int syncnt = 6;
        int linger2 = 60;    // s
        int defer_accept = 0;
        int window_clamp = 0;
        int user_timeout = 0; // ms, 0 = off
        int notsent_lowat = -1;
        int inq = 0;
        int tx_delay = 0;
        int rto_max_ms = 120000;
        int quickack = 0;
    } tcp_options{};
    SpinLock tcp_options_lock;
public:
    int64_t setsockopt(int level, int name, const uint8_t *value, uint32_t len) override {
        int64_t r = set_option(level, name, value, len);
        bool ka = (level == SOL_SOCKET && name == SO_KEEPALIVE)
                  || (level == IPPROTO_TCP && (name == TCP_KEEPIDLE || name == TCP_KEEPINTVL));
        if (r == 0 && ka) keepalive_changed();
        if (r == 0) {
            LockGuard g{tcb_lock};
            if (level == IPPROTO_TCP && name == TCP_MAXSEG) snd_mss = std::min<uint32_t>(peer_mss, route_mss());
            if (level == IPPROTO_TCP && name == TCP_QUICKACK) {
                int quick;
                { LockGuard g2{tcp_options_lock}; quick = tcp_options.quickack; }
                if (quick && dack_due) transmit(prepare_packet(ACK));
            }
            if ((level == IPPROTO_TCP && (name == TCP_NODELAY || name == TCP_CORK || name == TCP_MAXSEG))
                && (state == ESTABLISHED || state == CLOSE_WAIT)) {
                bool flush;
                {
                    LockGuard g2{tcp_options_lock};
                    flush = (name == TCP_NODELAY && tcp_options.nodelay) || (name == TCP_CORK && !tcp_options.cork);
                }
                try_send(flush);
            }
            has_space.trigger();
            has_data.trigger();
            poll_queue.notify(mask_locked());
        }
        return r;
    }

private:
    int64_t set_option(int level, int name, const uint8_t *value, uint32_t len) {
        if (level == SOL_SOCKET && name == SO_RCVBUF) {
            int rcvbuf;
            if (auto error = set_int(rcvbuf, value, len)) return error;
            if (rcvbuf <= 0) return Syscall::EINVAL;
            rcvbuf = std::max(2304, std::min<int>(rcvbuf, MAX_RCVBUF));
            {
                LockGuard g{options_lock};
                options.rcvbuf = rcvbuf;
            }
            adjust_rcvbuf(rcvbuf);
            return 0;
        }

        if (level == SOL_SOCKET && name == SO_SNDBUF) {
            int sndbuf;
            if (auto errno = set_int(sndbuf, value, len)) return errno;
            if (sndbuf <= 0) return Syscall::EINVAL;
            sndbuf = std::max(4608, std::min<int>(sndbuf, MAX_SNDBUF));
            {
                LockGuard g{options_lock};
                options.sndbuf = sndbuf;
            }
            adjust_sndbuf(sndbuf);
            return 0;
        }

        if (level != IPPROTO_TCP) return NetSockFile::setsockopt(level, name, value, len);
        if (name == TCP_CONGESTION) {
            if ((len == 4 || (len == 5 && value[4] == 0)) && value[0] == 'r' && value[1] == 'e' && value[2] == 'n' && value[3] == 'o') return 0;
            return Syscall::ENOENT;
        }
        int v;
        if (auto error = set_int(v, value, len)) return error;
        switch (name) {
            case TCP_MAXSEG: if (v && (v < 88 || v > 32767)) return Syscall::EINVAL; break;
            case TCP_KEEPIDLE:
            case TCP_KEEPINTVL: if (v < 1 || v > 32767) return Syscall::EINVAL; break;
            case TCP_KEEPCNT:
            case TCP_SYNCNT: if (v < 1 || v > 127) return Syscall::EINVAL; break;
            case TCP_USER_TIMEOUT:
            case TCP_DEFER_ACCEPT:
            case TCP_WINDOW_CLAMP:
            case TCP_TX_DELAY: if (v < 0) return Syscall::EINVAL; break;
            case TCP_RTO_MAX_MS: if (v < 1000 || v > 120000) return Syscall::EINVAL; break;
        }
        {
            LockGuard g{tcp_options_lock};
            switch (name) {
                case TCP_NODELAY: return set_int(tcp_options.nodelay, value, len);
                case TCP_MAXSEG: return set_int(tcp_options.maxseg, value, len);
                case TCP_CORK: return set_int(tcp_options.cork, value, len);
                case TCP_QUICKACK: return set_int(tcp_options.quickack, value, len);
                case TCP_KEEPIDLE: return set_int(tcp_options.keepidle, value, len);
                case TCP_KEEPINTVL: return set_int(tcp_options.keepintvl, value, len);
                case TCP_KEEPCNT: return set_int(tcp_options.keepcnt, value, len);
                case TCP_SYNCNT: return set_int(tcp_options.syncnt, value, len);
                case TCP_LINGER2: return set_int(tcp_options.linger2, value, len);
                case TCP_DEFER_ACCEPT: return set_int(tcp_options.defer_accept, value, len);
                case TCP_WINDOW_CLAMP: return set_int(tcp_options.window_clamp, value, len);
                case TCP_USER_TIMEOUT: return set_int(tcp_options.user_timeout, value, len);
                case TCP_NOTSENT_LOWAT: return set_int(tcp_options.notsent_lowat, value, len);
                case TCP_INQ: return set_int(tcp_options.inq, value, len);
                case TCP_TX_DELAY: return set_int(tcp_options.tx_delay, value, len);
                case TCP_RTO_MAX_MS: return set_int(tcp_options.rto_max_ms, value, len);
            }
        }
        return NetSockFile::setsockopt(level, name, value, len);
    }

public:
    int64_t getsockopt(int level, int name, uint8_t *value, uint32_t &len) override {
        if (level == SOL_SOCKET && name == SO_ACCEPTCONN) {
            LockGuard g{tcb_lock};
            return get_int(state == LISTEN, value, len);
        }
        if (level == IPPROTO_IP && name == IP_MTU) {
            LockGuard g{tcb_lock};
            if (!was_connected || state == CLOSE) return Syscall::ENOTCONN;
            auto r = route(dst_ip);
            if (!r.netif) return Syscall::ENETUNREACH;
            return get_int(r.netif->mtu, value, len);
        }
        if (level != IPPROTO_TCP) return NetSockFile::getsockopt(level, name, value, len);
        if (name == TCP_INFO) return get_tcp_info(value, len);
        if (name == TCP_CONGESTION) {
            len = std::min<uint32_t>(len, 5);
            memcpy(value, "reno", len);
            return 0;
        }
        if (name == TCP_MAXSEG) {
            LockGuard g{tcb_lock};
            if (was_connected) return get_int(snd_mss, value, len);
        }
        {
            LockGuard g{tcp_options_lock};
            switch (name) {
                case TCP_NODELAY: return get_int(tcp_options.nodelay, value, len);
                case TCP_MAXSEG: return get_int(tcp_options.maxseg ? tcp_options.maxseg : DEFAULT_MSS, value, len);
                case TCP_CORK: return get_int(tcp_options.cork, value, len);
                case TCP_QUICKACK: return get_int(tcp_options.quickack, value, len);
                case TCP_KEEPIDLE: return get_int(tcp_options.keepidle, value, len);
                case TCP_KEEPINTVL: return get_int(tcp_options.keepintvl, value, len);
                case TCP_KEEPCNT: return get_int(tcp_options.keepcnt, value, len);
                case TCP_SYNCNT: return get_int(tcp_options.syncnt, value, len);
                case TCP_LINGER2: return get_int(tcp_options.linger2, value, len);
                case TCP_DEFER_ACCEPT: return get_int(tcp_options.defer_accept, value, len);
                case TCP_WINDOW_CLAMP: return get_int(tcp_options.window_clamp, value, len);
                case TCP_USER_TIMEOUT: return get_int(tcp_options.user_timeout, value, len);
                case TCP_NOTSENT_LOWAT: return get_int(tcp_options.notsent_lowat, value, len);
                case TCP_INQ: return get_int(tcp_options.inq, value, len);
                case TCP_TX_DELAY: return get_int(tcp_options.tx_delay, value, len);
                case TCP_RTO_MAX_MS: return get_int(tcp_options.rto_max_ms, value, len);
            }
        }
        return NetSockFile::getsockopt(level, name, value, len);
    }
};

[[maybe_unused]] const RegisterSocketType tcp_socket{AF_INET, SOCK_STREAM, TcpSocketFile::create, nullptr};
[[maybe_unused]] const RegisterProtocol tcp_protocol{PROTO_TCP, TcpSocketFile::tcp_handler};
}
