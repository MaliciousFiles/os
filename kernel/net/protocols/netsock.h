#pragma once

#include "net/socket.h"
#include "async/spin_lock.h"

namespace Net {
class NetSockFile : public SocketFile {
protected:
    struct NetOptions {
        int tos = 0;
        int ttl = 64;
        unsigned char* options = nullptr;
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
    } net_options{};
    SpinLock net_options_lock;
public:
    NetSockFile(int type, int protocol) : SocketFile(AF_INET, type, protocol) {}

    int64_t setsockopt(int level, int name, const uint8_t *value, uint32_t len) override {
        if (level != IPPROTO_IP) return SocketFile::setsockopt(level, name, value, len);
        {
            LockGuard g{options_lock};
            switch (name) {
                case IP_TOS: return set_int(net_options.tos, value, len);
                case IP_TTL: return set_int(net_options.ttl, value, len);
                case IP_OPTIONS: { memcpy(&net_options.options, value, len); return 0; }
                case IP_RECVOPTS: return type == SOCK_DGRAM ? set_int(net_options.recvopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_RETOPTS: return type == SOCK_DGRAM ? set_int(net_options.retopts, value, len) : Syscall::ENOPROTOOPT;
                case IP_PKTINFO: return type == SOCK_DGRAM ? set_int(net_options.pktinfo, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTTL: return type == SOCK_DGRAM ? set_int(net_options.recvttl, value, len) : Syscall::ENOPROTOOPT;
                case IP_RECVTOS: return type == SOCK_DGRAM ? set_int(net_options.recvtos, value, len) : Syscall::ENOPROTOOPT;
                case IP_FREEBIND: return set_int(net_options.freebind, value, len);
                case IP_RECVORIGDSTADDR: return type == SOCK_DGRAM ? set_int(net_options.recvorigdstaddr, value, len) : Syscall::ENOPROTOOPT;
                case IP_MINTTL: return set_int(net_options.minttl, value, len);
                case IP_CHECKSUM: return type == SOCK_DGRAM ? set_int(net_options.checksum, value, len) : Syscall::ENOPROTOOPT;
                case IP_BIND_ADDRESS_NO_PORT: return set_int(net_options.bind_address_no_port, value, len);
                case IP_LOCAL_PORT_RANGE: return set_u32(net_options.local_port_range, value, len);
            }
        }
        return SocketFile::setsockopt(level, name, value, len);
    };

    int64_t getsockopt(int level, int name, uint8_t *value, uint32_t &len) override {
        if (level != IPPROTO_IP) return SocketFile::getsockopt(level, name, value, len);
        if (name == IP_PROTOCOL) return get_int(protocol, value, len);
        {
            LockGuard g{options_lock};
            switch (name) {
                case IP_TOS: return get_int(net_options.tos, value, len);
                case IP_TTL: return get_int(net_options.ttl, value, len);
                case IP_OPTIONS: { memcpy(value, net_options.options, len); return 0; }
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
