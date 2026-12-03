#pragma once

#include "net/socket.h"
#include "net/byte_order.h"
#include "net/netif.h"
#include "async/spin_lock.h"

namespace Net {
class NetSockFile : public SocketFile {
protected:
    struct NetOptions {
        int tos = 0;
        int ttl = 64;
        uint8_t options[40]{};
        uint8_t options_len = 0;
        int recvopts = 0;
        int retopts = 0;
        int pktinfo = 0;
        int recvttl = 0;
        int recvtos = 0;
        int freebind = 0;
        int recvorigdstaddr = 0;
        int minttl = 0;
        int checksum = 0;
        int bind_address_no_port = 0;
        uint32_t local_port_range = 0;
        int multicast_ttl = 1;
        int multicast_loop = 1;
        Ipv4Addr multicast_if = IPV4_ANY;
    } net_options{};
    SpinLock net_options_lock;
    // Transport owns membership/delivery; parsing and IP option state live here.
    virtual int64_t membership(Ipv4Addr, NetIf *, bool) { return Syscall::ENOPROTOOPT; }
public:
    NetSockFile(int type, int protocol) : SocketFile(AF_INET, type, protocol) {}

    int64_t setsockopt(int level, int name, const uint8_t *value, uint32_t len) override {
        if (level != IPPROTO_IP) return SocketFile::setsockopt(level, name, value, len);
        if (name == IP_ADD_MEMBERSHIP || name == IP_DROP_MEMBERSHIP) {
            if (type != SOCK_DGRAM) return Syscall::ENOPROTOOPT;
            if (len < 8) return Syscall::EINVAL;
            uint32_t raw[2];
            memcpy(raw, value, sizeof(raw));
            Ipv4Addr group = ntoh32(raw[0]), iface = ntoh32(raw[1]);
            if (!is_multicast(group)) return Syscall::EINVAL;
            NetIf *netif = iface == IPV4_ANY ? route(group).netif : nullptr;
            if (iface != IPV4_ANY) {
                for (auto *n = netifs(); n; n = n->next_registered) if (n->addr == iface) { netif = n; break; }
            }
            if (!netif) return Syscall::ENODEV;
            return membership(group, netif, name == IP_ADD_MEMBERSHIP);
        }
        {
            LockGuard g{net_options_lock};
            switch (name) {
                case IP_TOS:
                case IP_TTL:
                case IP_MINTTL: {
                    int v;
                    if (len >= sizeof(v)) memcpy(&v, value, sizeof(v));
                    else if (len) v = value[0];
                    else return Syscall::EINVAL;
                    if (name == IP_TTL && v == -1) v = 64;
                    if (v < (name == IP_TTL ? 1 : 0) || v > 255) return Syscall::EINVAL;
                    if (name == IP_TOS) net_options.tos = type == SOCK_STREAM ? v & ~3 : v;
                    else if (name == IP_TTL) net_options.ttl = v;
                    else net_options.minttl = v;
                    return 0;
                }
                case IP_OPTIONS: {
                    if (len > sizeof(net_options.options)) return Syscall::EINVAL;
                    for (uint32_t i = 0; i < len;) {
                        uint8_t kind = value[i];
                        if (kind == 0) break;
                        if (kind == 1) { ++i; continue; }
                        if (i + 1 >= len || value[i + 1] < 2 || value[i + 1] > len - i) return Syscall::EINVAL;
                        if (kind == 131 || kind == 137) return Syscall::EINVAL; // source routing unsupported
                        uint8_t n = value[i + 1];
                        if (kind == 7 && (n < 3 || value[i + 2] < 4 || value[i + 2] > n + 1)) return Syscall::EINVAL;
                        if (kind == 68 && (n < 4 || value[i + 2] < 5 || value[i + 2] > n + 1)) return Syscall::EINVAL;
                        i += n;
                    }
                    memset(net_options.options, 0, sizeof(net_options.options));
                    memcpy(net_options.options, value, len);
                    net_options.options_len = (len + 3) & ~3u; // EOL padding
                    return 0;
                }
                case IP_MULTICAST_TTL:
                case IP_MULTICAST_LOOP: {
                    if (type != SOCK_DGRAM) return Syscall::ENOPROTOOPT;
                    int v;
                    if (len >= sizeof(v)) memcpy(&v, value, sizeof(v));
                    else if (len) v = value[0];
                    else return Syscall::EINVAL;
                    if (name == IP_MULTICAST_LOOP) net_options.multicast_loop = v != 0;
                    else {
                        if (v == -1) v = 1;
                        if (v < 0 || v > 255) return Syscall::EINVAL;
                        net_options.multicast_ttl = v;
                    }
                    return 0;
                }
                case IP_MULTICAST_IF: {
                    if (type != SOCK_DGRAM) return Syscall::ENOPROTOOPT;
                    if (len < 4) return Syscall::EINVAL;
                    uint32_t raw[2]{};
                    memcpy(raw, value, len >= 8 ? 8 : 4);
                    net_options.multicast_if = ntoh32(len >= 8 ? raw[1] : raw[0]);
                    return 0;
                }
                case IP_RECVOPTS: return type == SOCK_DGRAM ? set_int(net_options.recvopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_RETOPTS: return type == SOCK_DGRAM ? set_int(net_options.retopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_PKTINFO: return type == SOCK_DGRAM ? set_int(net_options.pktinfo, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTTL: return type == SOCK_DGRAM ? set_int(net_options.recvttl, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTOS: return type == SOCK_DGRAM ? set_int(net_options.recvtos, value, len) : Syscall::ENOPROTOOPT;
                case IP_FREEBIND: return set_int(net_options.freebind, value, len);
                case IP_RECVORIGDSTADDR: return type == SOCK_DGRAM ? set_int(net_options.recvorigdstaddr, value, len) : Syscall::ENOPROTOOPT;
                case IP_CHECKSUM: return type == SOCK_DGRAM ? set_int(net_options.checksum, value, len) : Syscall::ENOPROTOOPT;
                case IP_BIND_ADDRESS_NO_PORT: return set_int(net_options.bind_address_no_port, value, len);
                case IP_LOCAL_PORT_RANGE: {
                    uint32_t range;
                    if (len < sizeof(range)) return Syscall::EINVAL;
                    memcpy(&range, value, sizeof(range));
                    uint16_t lo = range, hi = range >> 16;
                    if (lo && hi && lo >= hi) return Syscall::EINVAL;
                    net_options.local_port_range = range;
                    return 0;
                }
            }
        }
        return SocketFile::setsockopt(level, name, value, len);
    };

    int64_t getsockopt(int level, int name, uint8_t *value, uint32_t &len) override {
        if (level != IPPROTO_IP) return SocketFile::getsockopt(level, name, value, len);
        if (name == IP_PROTOCOL) return get_int(protocol, value, len);
        if (name == IP_MTU) {
            SockAddr peer;
            if (auto error = getpeername(peer)) return error;
            Ipv4Addr ip; uint16_t port;
            if (auto error = to_inet(peer, ip, port)) return error;
            auto r = route(ip);
            return r.netif ? get_int(r.netif->mtu, value, len) : Syscall::ENETUNREACH;
        }
        {
            LockGuard g{net_options_lock};
            switch (name) {
                case IP_TOS: return get_int(net_options.tos, value, len);
                case IP_TTL: return get_int(net_options.ttl, value, len);
                case IP_OPTIONS: {
                    len = std::min<uint32_t>(len, net_options.options_len);
                    memcpy(value, net_options.options, len);
                    return 0;
                }
                case IP_MULTICAST_TTL:
                case IP_MULTICAST_LOOP: {
                    if (type != SOCK_DGRAM) return Syscall::ENOPROTOOPT;
                    int v = name == IP_MULTICAST_TTL ? net_options.multicast_ttl : net_options.multicast_loop;
                    if (len && len < sizeof(int)) { value[0] = v; len = 1; return 0; }
                    return get_int(v, value, len);
                }
                case IP_MULTICAST_IF:
                    if (type != SOCK_DGRAM) return Syscall::ENOPROTOOPT;
                    return get_int(hton32(net_options.multicast_if), value, len);
                case IP_RECVOPTS: return type == SOCK_DGRAM ? get_int(net_options.recvopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_RETOPTS: return type == SOCK_DGRAM ? get_int(net_options.retopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_PKTINFO: return type == SOCK_DGRAM ? get_int(net_options.pktinfo, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTTL: return type == SOCK_DGRAM ? get_int(net_options.recvttl, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTOS: return type == SOCK_DGRAM ? get_int(net_options.recvtos, value, len) : Syscall::ENOPROTOOPT;
                case IP_FREEBIND: return get_int(net_options.freebind, value, len);
                case IP_RECVORIGDSTADDR: return type == SOCK_DGRAM ? get_int(net_options.recvorigdstaddr, value, len) : Syscall::ENOPROTOOPT;
                case IP_MINTTL: return get_int(net_options.minttl, value, len);
                case IP_CHECKSUM: return type == SOCK_DGRAM ? get_int(net_options.checksum, value, len) : Syscall::ENOPROTOOPT;
                case IP_BIND_ADDRESS_NO_PORT: return get_int(net_options.bind_address_no_port, value, len);
                case IP_LOCAL_PORT_RANGE: return get_u32(net_options.local_port_range, value, len);
            }
        }
        return SocketFile::getsockopt(level, name, value, len);
    }
};
}
