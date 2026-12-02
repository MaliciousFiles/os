/*
 * UDP over loopback (and multicast as LAN discovery uses it), checked
 * against Linux's behavior: this program prints the same lines on Linux.
 *
 * A datagram sent here arrives a little later (the kernel delivers it from
 * its event loop), so a check that expects one uses a blocking recv, and a
 * check that expects none waits a moment first.
 */

#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures = 0;

static void check(int ok, const char *name) {
  char line[128];
  const char *prefix = ok ? "ok   " : "FAIL ";
  size_t p = strlen(prefix), n = strlen(name);
  if (n > sizeof(line) - p - 1) n = sizeof(line) - p - 1;
  memcpy(line, prefix, p);
  memcpy(line + p, name, n);
  line[p + n] = '\0';
  puts(line);
  if (!ok) failures++;
}

#define FAILS_WITH(call, error) ((call) == -1 && errno == (error))

static struct sockaddr_in inet(uint32_t addr, uint16_t port) {
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(addr);
  sa.sin_port = htons(port);
  return sa;
}

#define SA(x) ((struct sockaddr *)&(x))

static uint16_t port_of(int fd) {
  struct sockaddr_in sa;
  socklen_t len = sizeof(sa);
  if (getsockname(fd, SA(sa), &len) != 0) return 0;
  return ntohs(sa.sin_port);
}

static void settle(void) { usleep(50000); }

int main(void) {
  char buf[64];
  int sv[2];
  struct sockaddr_in from;
  socklen_t from_len;

  int a = socket(AF_INET, SOCK_DGRAM, 0);
  int b = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  check(a >= 0 && b >= 0, "socket AF_INET SOCK_DGRAM");
  check(FAILS_WITH(socket(AF_INET, SOCK_DGRAM, IPPROTO_TCP), EPROTONOSUPPORT), "socket: UDP with IPPROTO_TCP");
  check(FAILS_WITH(socketpair(AF_INET, SOCK_DGRAM, 0, sv), EOPNOTSUPP), "socketpair AF_INET: EOPNOTSUPP");

  struct sockaddr_in name;
  socklen_t len = sizeof(name);
  check(getsockname(a, SA(name), &len) == 0 && len == sizeof(name) && name.sin_family == AF_INET &&
            name.sin_port == 0 && name.sin_addr.s_addr == 0,
        "getsockname before bind: 0.0.0.0:0");

  // binding
  struct sockaddr_in a_addr = inet(INADDR_LOOPBACK, 5000);
  check(bind(a, SA(a_addr), sizeof(a_addr)) == 0, "bind 127.0.0.1:5000");
  check(port_of(a) == 5000, "getsockname: port 5000");
  check(FAILS_WITH(bind(b, SA(a_addr), sizeof(a_addr)), EADDRINUSE), "bind the same port: EADDRINUSE");
  struct sockaddr_in any0 = inet(INADDR_LOOPBACK, 0);
  check(bind(b, SA(any0), sizeof(any0)) == 0 && port_of(b) != 0, "bind port 0: a free port");
  check(FAILS_WITH(bind(a, SA(any0), sizeof(any0)), EINVAL), "bind twice: EINVAL");
  struct sockaddr_in not_ours = inet(0x0A0B0C0D, 0); // 10.11.12.13
  int c = socket(AF_INET, SOCK_DGRAM, 0);
  check(FAILS_WITH(bind(c, SA(not_ours), sizeof(not_ours)), EADDRNOTAVAIL), "bind an address not ours: EADDRNOTAVAIL");

  // datagrams
  check(sendto(b, "ping", 4, 0, SA(a_addr), sizeof(a_addr)) == 4, "sendto");
  from_len = sizeof(from);
  check(recvfrom(a, buf, sizeof(buf), 0, SA(from), &from_len) == 4 && memcmp(buf, "ping", 4) == 0,
        "recvfrom gets the datagram");
  check(from_len == sizeof(from) && ntohl(from.sin_addr.s_addr) == INADDR_LOOPBACK &&
            ntohs(from.sin_port) == port_of(b),
        "recvfrom: the sender's address");

  sendto(b, "one", 3, 0, SA(a_addr), sizeof(a_addr));
  sendto(b, "two!", 4, 0, SA(a_addr), sizeof(a_addr));
  check(recv(a, buf, sizeof(buf), 0) == 3 && memcmp(buf, "one", 3) == 0, "boundaries kept: first");
  check(recv(a, buf, sizeof(buf), 0) == 4 && memcmp(buf, "two!", 4) == 0, "boundaries kept: second");

  sendto(b, "peekaboo", 8, 0, SA(a_addr), sizeof(a_addr));
  check(recv(a, buf, sizeof(buf), MSG_PEEK) == 8, "MSG_PEEK");
  check(recv(a, buf, 4, 0) == 4 && memcmp(buf, "peek", 4) == 0, "short buffer: cut short");
  check(FAILS_WITH(recv(a, buf, sizeof(buf), MSG_DONTWAIT), EAGAIN), "the rest is gone");
  sendto(b, "0123456789", 10, 0, SA(a_addr), sizeof(a_addr));
  check(recv(a, buf, 4, MSG_TRUNC) == 10, "MSG_TRUNC: the real length");

  // sending binds an unbound socket
  check(sendto(c, "auto", 4, 0, SA(a_addr), sizeof(a_addr)) == 4, "sendto from an unbound socket");
  from_len = sizeof(from);
  check(recvfrom(a, buf, sizeof(buf), 0, SA(from), &from_len) == 4 && ntohs(from.sin_port) != 0 &&
            ntohs(from.sin_port) == port_of(c),
        "it got a port");

  // connected
  check(FAILS_WITH(send(b, "x", 1, 0), EDESTADDRREQ), "send unconnected: EDESTADDRREQ");
  check(FAILS_WITH(getpeername(b, SA(name), &len), ENOTCONN), "getpeername unconnected: ENOTCONN");
  check(connect(b, SA(a_addr), sizeof(a_addr)) == 0, "connect");
  len = sizeof(name);
  check(getpeername(b, SA(name), &len) == 0 && ntohs(name.sin_port) == 5000, "getpeername");
  check(send(b, "conn", 4, 0) == 4 && recv(a, buf, sizeof(buf), 0) == 4 && memcmp(buf, "conn", 4) == 0,
        "send connected");
  check(write(b, "wr", 2) == 2 && read(a, buf, sizeof(buf)) == 2, "write/read");
  struct sockaddr_in b_addr = inet(INADDR_LOOPBACK, port_of(b));
  sendto(c, "stranger", 8, 0, SA(b_addr), sizeof(b_addr));
  settle();
  check(FAILS_WITH(recv(b, buf, sizeof(buf), MSG_DONTWAIT), EAGAIN), "connected: others filtered out");
  sendto(a, "peer", 4, 0, SA(b_addr), sizeof(b_addr));
  check(recv(b, buf, sizeof(buf), 0) == 4 && memcmp(buf, "peer", 4) == 0, "connected: the peer gets in");
  struct sockaddr unspec = {.sa_family = AF_UNSPEC};
  check(connect(b, &unspec, sizeof(unspec)) == 0 && FAILS_WITH(getpeername(b, SA(name), &len), ENOTCONN),
        "connect AF_UNSPEC: disconnected");

  // broadcast needs SO_BROADCAST
  struct sockaddr_in everyone = inet(INADDR_BROADCAST, 5000);
  check(FAILS_WITH(sendto(c, "all", 3, 0, SA(everyone), sizeof(everyone)), EACCES), "broadcast: EACCES");

  // SO_REUSEADDR: two sockets on one port
  int r1 = socket(AF_INET, SOCK_DGRAM, 0), r2 = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
  struct sockaddr_in shared = inet(INADDR_ANY, 6000);
  setsockopt(r1, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  setsockopt(r2, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  check(bind(r1, SA(shared), sizeof(shared)) == 0 && bind(r2, SA(shared), sizeof(shared)) == 0,
        "SO_REUSEADDR: both bind");

  // multicast, the way Minecraft's LAN discovery does it
  int listener = socket(AF_INET, SOCK_DGRAM, 0), announcer = socket(AF_INET, SOCK_DGRAM, 0);
  int value = 0;
  len = sizeof(value);
  check(getsockopt(announcer, IPPROTO_IP, IP_MULTICAST_TTL, &value, &len) == 0 && value == 1, "IP_MULTICAST_TTL: 1");
  len = sizeof(value);
  check(getsockopt(announcer, IPPROTO_IP, IP_MULTICAST_LOOP, &value, &len) == 0 && value == 1,
        "IP_MULTICAST_LOOP: on");
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in lan = inet(INADDR_ANY, 4445);
  check(bind(listener, SA(lan), sizeof(lan)) == 0, "bind 0.0.0.0:4445");
  struct sockaddr_in group = inet(0xE000023C, 4445); // 224.0.2.60
  struct ip_mreq mreq = {.imr_multiaddr = group.sin_addr, .imr_interface = {htonl(INADDR_ANY)}};
  check(sendto(announcer, "[MOTD]", 6, 0, SA(group), sizeof(group)) == 6, "send to the group before joining");
  settle();
  check(FAILS_WITH(recv(listener, buf, sizeof(buf), MSG_DONTWAIT), EAGAIN), "not joined: nothing");
  check(setsockopt(listener, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) == 0, "IP_ADD_MEMBERSHIP");
  check(FAILS_WITH(setsockopt(listener, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)), EADDRINUSE),
        "join twice: EADDRINUSE");
  check(sendto(announcer, "[MOTD]world[/MOTD]", 18, 0, SA(group), sizeof(group)) == 18, "send to the group");
  settle();
  check(recv(listener, buf, sizeof(buf), MSG_DONTWAIT) == 18 && memcmp(buf, "[MOTD]", 6) == 0,
        "joined: the announcement arrives");
  check(setsockopt(listener, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)) == 0, "IP_DROP_MEMBERSHIP");
  check(FAILS_WITH(setsockopt(listener, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq)), EADDRNOTAVAIL),
        "drop twice: EADDRNOTAVAIL");

  close(a);
  close(b);
  close(c);
  close(r1);
  close(r2);
  close(listener);
  close(announcer);

  // the port is free again once its socket is closed
  int again = socket(AF_INET, SOCK_DGRAM, 0);
  check(bind(again, SA(a_addr), sizeof(a_addr)) == 0, "port free after close");
  close(again);

  puts(failures ? "some checks failed" : "done");
  return 0;
}
