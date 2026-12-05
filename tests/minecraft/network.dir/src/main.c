#include "../../probe.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <poll.h>

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int ready = listener >= 0 && bind(listener, (void *)&address, size) == 0 &&
        listen(listener, 4) == 0 && getsockname(listener, (void *)&address, &size) == 0;
    CHECK("net_loopback_listen", ready);
    if (ready) {
        int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        int r = connect(client, (void *)&address, size);
        CHECK("net_nonblocking_connect", !r || (r == -1 && errno == EINPROGRESS));
        int server = accept4(listener, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
        CHECK("net_accept4", server >= 0 && (fcntl(server, F_GETFL) & O_NONBLOCK) && (fcntl(server, F_GETFD) & FD_CLOEXEC));
        if (server >= 0 && client >= 0) {
            int ep = epoll_create1(0);
            struct epoll_event watch = {.events = EPOLLOUT, .data.fd = client};
            CHECK("net_connect_epollout", ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, client, &watch) && epoll_wait(ep, &watch, 1, 1000) == 1);
            int error = -1; socklen_t n = sizeof(error);
            CHECK("net_connect_so_error", !getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &n) && !error);
            int one = 1;
            RESULT("net_tcp_nodelay", RAW(54, client, 6, 1, &one, sizeof(one), 0), 0);
            CHECK("net_keepalive", setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == 0);
            CHECK("net_send", send(client, "minecraft", 9, MSG_NOSIGNAL) == 9);
            if (ep >= 0) epoll_ctl(ep, EPOLL_CTL_DEL, client, 0);
            watch.events = EPOLLIN; watch.data.fd = server;
            CHECK("net_nio_selector", ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, server, &watch) && epoll_wait(ep, &watch, 1, 1000) >= 1);
            char bytes[16] = {0};
            int total = 0;
            for (int attempt = 0; total < 9 && attempt < 10; ++attempt) {
                struct pollfd readable = {server, POLLIN, 0};
                if (poll(&readable, 1, 1000) != 1) break;
                int nread = recv(server, bytes + total, 9 - total, 0);
                if (nread > 0) total += nread;
                else if (nread == 0 || errno != EAGAIN) break;
            }
            CHECK("net_receive_payload", total == 9 && !memcmp(bytes, "minecraft", 9));
            CHECK("net_shutdown", shutdown(client, SHUT_WR) == 0);
            struct pollfd readable = {server, POLLIN, 0};
            CHECK("net_eof", poll(&readable, 1, 1000) == 1 && recv(server, bytes, sizeof(bytes), 0) == 0);
            struct sockaddr_in peer;
            size = sizeof(peer);
            CHECK("net_peername", getpeername(server, (void *)&peer, &size) == 0 && peer.sin_family == AF_INET);
            if (ep >= 0) close(ep);
        }
        if (server >= 0) close(server);
        if (client >= 0) close(client);
    }
    if (listener >= 0) close(listener);
    int event = eventfd(0, EFD_NONBLOCK), ep = epoll_create1(0);
    struct epoll_event watch = {.events = EPOLLIN, .data.fd = event};
    eventfd_t count = 0;
    CHECK("net_selector_wakeup", event >= 0 && ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, event, &watch) &&
        !eventfd_write(event, 1) && epoll_wait(ep, &watch, 1, 1000) == 1 && !eventfd_read(event, &count) && count == 1);
    if (ep >= 0) close(ep);
    if (event >= 0) close(event);
    struct timespec_abi { long sec, nsec; } zero = {0};
    RESULT("net_ppoll", RAW(271, 0, 0, &zero, 0, 8, 0), 0);
    RESULT("net_select", RAW(23, 0, 0, 0, 0, &zero, 0), 0);
    RESULT("net_pselect6", RAW(270, 0, 0, 0, 0, &zero, 0), 0);
    DEFER("net_dns_external_tcp_udp_loss_backpressure_ipv6_java_nio");
    return finish();
}
