/*
 * Black-box TCP/IPv4 loopback regression, using only the public syscall ABI.
 * Build: make -C user ../tcp.dir/sbin/init; make tcp.test
 * Also runs on Linux: g++ -O2 tcp.dir/src/main.cc -o /tmp/tcp-test
 *
 * No fixed ports, packet-boundary assumptions, exact buffer sizes, or sleeps
 * used as synchronization. All sockets have bounded I/O waits. Only the parent
 * prints; child results are checked through waitpid. A failed prerequisite
 * stops the test rather than cascading into uninitialized descriptors/hangs.
 * Loopback cannot prove loss recovery, malformed-packet handling, or external
 * NIC routing: those need packet injection/a separate host.
 */
extern "C" {
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
}

static int failures;
#define FAILS(call, error) ((call) == -1 && errno == (error))

static void check(bool ok, const char *name) {
  char line[160];
  const char *prefix = ok ? "ok   " : "FAIL ";
  size_t n = strlen(name);
  if (n > sizeof(line) - 6) n = sizeof(line) - 6;
  memcpy(line, prefix, 5);
  memcpy(line + 5, name, n);
  line[5 + n] = 0;
  puts(line);
  if (!ok) ++failures;
}

static void need(bool ok, const char *name) {
  check(ok, name);
  if (!ok) _exit(1);
}

static sockaddr *sa(sockaddr_in &a) { return reinterpret_cast<sockaddr *>(&a); }
static sockaddr_in address(unsigned ip, unsigned short port = 0) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(ip);
  a.sin_port = htons(port);
  return a;
}

static bool option(int fd, int level, int name, int v) {
  return setsockopt(fd, level, name, &v, sizeof(v)) == 0;
}

static bool getint(int fd, int level, int name, int expected) {
  int v = -1;
  socklen_t len = sizeof(v);
  return getsockopt(fd, level, name, &v, &len) == 0 && len == sizeof(v) && v == expected;
}

static bool bounded(int fd) {
  // Linux x86-64 timeval ABI (the tiny libc has no sys/time.h).
  struct { long sec, usec; } timeout{2, 0};
  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
         setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
}

static int sock(int flags = 0) {
  int fd = socket(AF_INET, SOCK_STREAM | flags, IPPROTO_TCP);
  if (fd < 0 || !bounded(fd)) {
    check(false, "socket setup");
    _exit(1);
  }
  return fd;
}

static bool name(int fd, sockaddr_in &a, bool peer = false) {
  socklen_t len = sizeof(a);
  int r = peer ? getpeername(fd, sa(a), &len) : getsockname(fd, sa(a), &len);
  return r == 0 && len == sizeof(a) && a.sin_family == AF_INET;
}

static bool same(const sockaddr_in &a, const sockaddr_in &b) {
  return a.sin_family == b.sin_family && a.sin_port == b.sin_port &&
         a.sin_addr.s_addr == b.sin_addr.s_addr;
}

// poll ABI, absent from the tiny libc's headers. Linux x86-64 SYS_poll = 7.
enum { IN = 1, PRI = 2, OUT = 4, ERR = 8, RDHUP = 0x2000 };
static bool ready(int fd, short events, int timeout = 2000) {
  struct { int fd; short events, revents; } p{fd, events, 0};
  long result = syscall(7, reinterpret_cast<long>(&p), 1, timeout, 0, 0, 0);
  if (result == -1) {
    check(false, errno == ENOSYS ? "poll unsupported (ENOSYS)" : "poll syscall failed");
    _exit(1);
  }
  return result == 1 && (p.revents & events) != 0;
}

static int listener(sockaddr_in &a, int flags = 0) {
  int fd = sock(flags);
  if (bind(fd, sa(a), sizeof(a)) || !name(fd, a) || listen(fd, 16)) {
    check(false, "listener setup");
    _exit(1);
  }
  return fd;
}

struct Pair { int c, s; };
static Pair pair() {
  sockaddr_in a = address(INADDR_LOOPBACK);
  int l = listener(a), c = sock();
  if (connect(c, sa(a), sizeof(a))) {
    check(false, "pair connect");
    _exit(1);
  }
  int s = accept(l, nullptr, nullptr);
  if (s < 0 || !bounded(s)) {
    check(false, "pair accept");
    _exit(1);
  }
  close(l);
  return {c, s};
}
static void dispose(Pair p) { close(p.c); close(p.s); }

static bool sendall(int fd, const void *data, size_t len) {
  const char *p = static_cast<const char *>(data);
  while (len) {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n; len -= n;
  }
  return true;
}
static bool recvall(int fd, void *data, size_t len) {
  char *p = static_cast<char *>(data);
  while (len) {
    ssize_t n = recv(fd, p, len, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n; len -= n;
  }
  return true;
}
static bool child_ok(pid_t pid) {
  int status = 0;
  return pid > 0 && waitpid(pid, &status, 0) == pid &&
         WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
static unsigned char pattern(size_t at, unsigned seed) {
  return static_cast<unsigned char>((at * 37 + (at >> 8) * 19 + seed) & 255);
}

static void binding() {
  puts("[1] socket API and binding");
  check(FAILS(socket(AF_INET, SOCK_STREAM, IPPROTO_UDP), EPROTONOSUPPORT), "reject non-TCP protocol");
  int fd = sock(SOCK_NONBLOCK | SOCK_CLOEXEC);
  check((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC,
        "creation flags NONBLOCK and CLOEXEC");
  check(getint(fd, SOL_SOCKET, SO_TYPE, SOCK_STREAM) &&
        getint(fd, SOL_SOCKET, SO_DOMAIN, AF_INET) &&
        getint(fd, SOL_SOCKET, SO_PROTOCOL, IPPROTO_TCP), "TCP socket identity");
  sockaddr_in a{};
  check(name(fd, a) && a.sin_port == 0 && a.sin_addr.s_addr == 0, "fresh socket is unbound");
  socklen_t len = sizeof(a);
  check(FAILS(getpeername(fd, sa(a), &len), ENOTCONN), "unconnected peer name");
  check(FAILS(shutdown(fd, SHUT_WR), ENOTCONN), "unconnected shutdown");
  a = address(0xc0000201);
  check(FAILS(bind(fd, sa(a), sizeof(a)), EADDRNOTAVAIL), "reject nonlocal bind");
  a = address(INADDR_LOOPBACK);
  need(bind(fd, sa(a), sizeof(a)) == 0 && name(fd, a) && a.sin_port != 0,
       "bind port zero allocates a port");
  check(FAILS(bind(fd, sa(a), sizeof(a)), EINVAL), "reject second bind");
  int other = sock();
  check(FAILS(bind(other, sa(a), sizeof(a)), EADDRINUSE), "exclusive address collision");
  close(other);
  need(listen(fd, 8) == 0, "listen on bound socket");
  check(getint(fd, SOL_SOCKET, SO_ACCEPTCONN, 1), "listener SO_ACCEPTCONN");
  check(FAILS(accept(fd, nullptr, nullptr), EAGAIN), "empty nonblocking accept");
  check(listen(fd, 16) == 0, "listen updates backlog");
  close(fd);
  other = sock();
  check(bind(other, sa(a), sizeof(a)) == 0, "closed unused listener releases port");
  close(other);
  fd = sock();
  need(listen(fd, 4) == 0 && name(fd, a) && a.sin_port != 0, "listen implicitly binds");
  close(fd);
}

static void routing() {
  puts("[2] localhost routes and endpoint names");
  // Wildcard, canonical loopback, another /8 address, and connect(0.0.0.0).
  const unsigned binds[] = {INADDR_ANY, INADDR_LOOPBACK, 0x7f000002, INADDR_ANY};
  const unsigned dests[] = {0x7f00002a, INADDR_LOOPBACK, 0x7f000002, INADDR_ANY};
  bool routes = true, names = true;
  for (int i = 0; i < 4; ++i) {
    sockaddr_in a = address(binds[i]);
    int l = listener(a), c = sock();
    a.sin_addr.s_addr = htonl(dests[i]);
    need(connect(c, sa(a), sizeof(a)) == 0, "loopback route connects");
    sockaddr_in reported{};
    socklen_t len = sizeof(reported);
    int s = accept(l, sa(reported), &len);
    need(s >= 0 && bounded(s), "loopback route accepts");
    sockaddr_in cl{}, cp{}, sl{}, sp{};
    names &= name(c, cl) && name(c, cp, true) && name(s, sl) && name(s, sp, true) &&
             same(cl, sp) && same(cp, sl) && same(reported, cl) && len == sizeof(reported) &&
             cp.sin_port == a.sin_port && cl.sin_port != 0 &&
             cp.sin_addr.s_addr == htonl(dests[i] ? dests[i] : INADDR_LOOPBACK);
    char b = 0;
    routes &= sendall(c, "R", 1) && recvall(s, &b, 1) && b == 'R' &&
              sendall(s, "S", 1) && recvall(c, &b, 1) && b == 'S';
    close(l); dispose({c, s});
  }
  check(names, "client/server endpoint tuples agree on every route");
  check(routes, "bidirectional data on every loopback route");

  sockaddr_in a = address(INADDR_LOOPBACK);
  int l = listener(a), c = sock();
  sockaddr_in source = address(0x7f000003);
  need(bind(c, sa(source), sizeof(source)) == 0 && name(c, source), "explicit client source bind");
  need(connect(c, sa(a), sizeof(a)) == 0, "connect with explicit loopback source");
  int s = accept(l, nullptr, nullptr);
  need(s >= 0 && bounded(s), "accept explicit source");
  sockaddr_in peer{};
  check(name(s, peer, true) && same(peer, source), "explicit source IP and port preserved");
  close(l); dispose({c, s});
}

static void handshake() {
  puts("[3] asynchronous handshake and readiness");
  sockaddr_in a = address(INADDR_LOOPBACK);
  int l = listener(a, SOCK_NONBLOCK), c = sock(SOCK_NONBLOCK);
  check(!ready(l, IN, 0), "empty listener is not readable");
  int r = connect(c, sa(a), sizeof(a));
  need(r == 0 || (r == -1 && errno == EINPROGRESS), "nonblocking connect starts handshake");
  need(ready(c, OUT), "connect completion is writable");
  check(getint(c, SOL_SOCKET, SO_ERROR, 0), "successful connect SO_ERROR");
  need(ready(l, IN), "pending accept makes listener readable");
  int s = accept4(l, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
  need(s >= 0 && bounded(s), "accept4 pending connection");
  check((fcntl(s, F_GETFL) & O_NONBLOCK) && fcntl(s, F_GETFD) == FD_CLOEXEC,
        "accept4 applies both descriptor flags");
  // Linux may report the first nonblocking completion through connect() = 0.
  r = connect(c, sa(a), sizeof(a));
  if (r == 0) r = connect(c, sa(a), sizeof(a));
  check(r == -1 && errno == EISCONN, "connected socket rejects reconnect");
  check(!ready(l, IN, 0), "accept drains listener readiness");
  char b;
  check(FAILS(recv(s, &b, 1, 0), EAGAIN), "accepted nonblocking socket starts empty");
  close(l); dispose({c, s});

  // Reserve a bound but non-listening port: no race with an arbitrary free port.
  int reserved = sock();
  a = address(INADDR_LOOPBACK);
  need(bind(reserved, sa(a), sizeof(a)) == 0 && name(reserved, a), "reserve refused destination");
  c = sock();
  check(FAILS(connect(c, sa(a), sizeof(a)), ECONNREFUSED), "blocking connect receives refusal");
  close(c);
  c = sock(SOCK_NONBLOCK);
  r = connect(c, sa(a), sizeof(a));
  bool refused = r == -1 && errno == ECONNREFUSED;
  if (r == -1 && errno == EINPROGRESS)
    refused = ready(c, ERR | OUT) && getint(c, SOL_SOCKET, SO_ERROR, ECONNREFUSED);
  check(refused, "nonblocking connect reports refusal");
  check(getint(c, SOL_SOCKET, SO_ERROR, 0), "SO_ERROR clears after retrieval");
  close(c); close(reserved);
}

static void streams() {
  puts("[4] byte streams, peeking, options, and descriptors");
  Pair p = pair();
  check(getint(p.s, SOL_SOCKET, SO_ACCEPTCONN, 0), "accepted socket is not a listener");
  check(option(p.c, IPPROTO_TCP, TCP_NODELAY, 1) && getint(p.c, IPPROTO_TCP, TCP_NODELAY, 1),
        "TCP_NODELAY round trip");
  check(option(p.s, SOL_SOCKET, SO_KEEPALIVE, 1) && getint(p.s, SOL_SOCKET, SO_KEEPALIVE, 1),
        "SO_KEEPALIVE round trip");
  tcp_info info{};
  socklen_t len = sizeof(info);
  check(getsockopt(p.c, IPPROTO_TCP, TCP_INFO, &info, &len) == 0 &&
        info.tcpi_state == TCP_ESTABLISHED && info.tcpi_snd_mss > 0, "TCP_INFO established and MSS");
  char b[32]{};
  check(send(p.c, b, 0, 0) == 0 && recv(p.s, b, 0, 0) == 0, "zero-length I/O");
  check(FAILS(recv(p.s, b, 1, MSG_DONTWAIT), EAGAIN), "MSG_DONTWAIT on empty blocking socket");
  check(!(fcntl(p.s, F_GETFL) & O_NONBLOCK), "MSG_DONTWAIT does not change file flags");
  need(sendall(p.c, "abc", 3) && sendall(p.c, "defgh", 5), "multiple writes enqueue stream");
  need(ready(p.s, IN), "data makes receiver readable");
  check(recv(p.s, b, 3, MSG_PEEK | MSG_WAITALL) == 3 && !memcmp(b, "abc", 3), "MSG_PEEK observes prefix");
  check(recv(p.s, b, 3, MSG_PEEK | MSG_WAITALL) == 3 && !memcmp(b, "abc", 3), "repeated peek does not consume");
  need(recv(p.s, b, 8, MSG_WAITALL) == 8 && !memcmp(b, "abcdefgh", 8), "MSG_WAITALL spans writes");
  check(!ready(p.s, IN, 0), "drained stream is not readable");
  const unsigned char binary[] = {0, 255, 128, 0, 13, 10, 1};
  need(write(p.s, binary, sizeof(binary)) == sizeof(binary) && recvall(p.c, b, sizeof(binary)) &&
       !memcmp(b, binary, sizeof(binary)), "binary data via write and recv");
  int duplicate = 100;
  need(dup3(p.c, duplicate, O_CLOEXEC) == duplicate && close(p.c) == 0, "duplicate keeps connection alive");
  p.c = duplicate;
  need(sendall(p.s, "d", 1) && read(p.c, b, 1) == 1 && b[0] == 'd', "data survives original descriptor close");
  check(fcntl(p.c, F_SETFL, O_NONBLOCK) == 0 && FAILS(read(p.c, b, 1), EAGAIN), "fcntl enables nonblocking reads");
  check(fcntl(p.c, F_SETFL, 0) == 0, "fcntl restores blocking reads");
  // Accepted children must outlive the listener (pair() already closed it).
  check(sendall(p.c, "live", 4) && recvall(p.s, b, 4) && !memcmp(b, "live", 4), "connection survives listener close");
  dispose(p);
}

static void multiplex() {
  puts("[5] queued clients and four-tuple demultiplexing");
  constexpr int count = 8;
  int clients[count], servers[count];
  sockaddr_in a = address(INADDR_ANY), client_names[count];
  int l = listener(a);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bool unique = true;
  for (int i = 0; i < count; ++i) {
    clients[i] = sock();
    need(connect(clients[i], sa(a), sizeof(a)) == 0 && name(clients[i], client_names[i]), "queue client before accept");
    for (int j = 0; j < i; ++j) unique &= client_names[j].sin_port != client_names[i].sin_port;
    unsigned char id = i;
    need(sendall(clients[i], &id, 1), "queued client sends before accept");
  }
  bool routed = true;
  unsigned seen = 0;
  for (int i = 0; i < count; ++i) {
    servers[i] = accept(l, nullptr, nullptr);
    need(servers[i] >= 0 && bounded(servers[i]), "accept queued client");
    unsigned char id = 255;
    sockaddr_in peer{};
    need(recvall(servers[i], &id, 1) && id < count, "accepted child receives queued data");
    routed &= !(seen & (1u << id)) && name(servers[i], peer, true) && same(peer, client_names[id]);
    seen |= 1u << id;
    id ^= 0x80;
    need(sendall(servers[i], &id, 1), "reply on accepted child");
  }
  close(l);
  for (int i = count - 1; i >= 0; --i) {
    unsigned char id = 0;
    routed &= recvall(clients[i], &id, 1) && id == (i ^ 0x80);
    close(clients[i]); close(servers[i]);
  }
  check(unique, "concurrent clients get distinct source ports");
  check(routed && seen == (1u << count) - 1, "no cross-talk between queued connections");
}

static void bulk() {
  puts("[6] segmented transfer and receive-window reopening");
  Pair p = pair();
  need(option(p.c, SOL_SOCKET, SO_SNDBUF, 8192) && option(p.s, SOL_SOCKET, SO_RCVBUF, 8192),
       "configure small buffers");
  // Fill without a reader, with an explicit ceiling so a broken implementation
  // cannot turn the test into an unbounded allocation/loop.
  unsigned char b[4096];
  size_t total = 0;
  bool blocked = false;
  while (total < 1024 * 1024) {
    for (size_t i = 0; i < sizeof(b); ++i) b[i] = pattern(total + i, 7);
    ssize_t n = send(p.c, b, sizeof(b), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0) { blocked = errno == EAGAIN; break; }
    if (!n) break;
    total += n;
  }
  need(blocked && total > 0, "nonblocking send reaches backpressure");
  size_t drained = 0;
  bool intact = true;
  while (drained < total) {
    size_t want = total - drained;
    if (want > sizeof(b)) want = sizeof(b);
    ssize_t n = recv(p.s, b, want, 0);
    if (n <= 0) { intact = false; break; }
    for (ssize_t i = 0; i < n; ++i) intact &= b[i] == pattern(drained + i, 7);
    drained += n;
  }
  need(intact && drained == total, "drain preserves every byte across window updates");
  need(ready(p.c, OUT), "draining restores sender readiness");
  need(sendall(p.c, "resume", 6) && recvall(p.s, b, 6) && !memcmp(b, "resume", 6), "send resumes after backpressure");

  // A real concurrent reader, mismatched chunk sizes, >64 KiB in each direction.
  // Finish by FIN, not a byte-count guessed from how writes were segmented.
  constexpr size_t bytes = 256 * 1024 + 137;
  pid_t child = fork();
  if (child == 0) {
    close(p.c);
    unsigned char data[997];
    size_t at = 0;
    bool ok = true;
    while (at < bytes) {
      size_t want = bytes - at;
      if (want > sizeof(data)) want = sizeof(data);
      ssize_t n = recv(p.s, data, want, 0);
      if (n <= 0) _exit(1);
      for (ssize_t i = 0; i < n; ++i) ok &= data[i] == pattern(at + i, 29);
      at += n;
    }
    ok &= recv(p.s, data, 1, 0) == 0;
    for (at = 0; at < bytes;) {
      size_t n = bytes - at;
      if (n > sizeof(data)) n = sizeof(data);
      for (size_t i = 0; i < n; ++i) data[i] = pattern(at + i, 83);
      if (!sendall(p.s, data, n)) _exit(1);
      at += n;
    }
    ok &= shutdown(p.s, SHUT_WR) == 0;
    close(p.s);
    _exit(ok ? 0 : 1);
  }
  need(child > 0, "fork bulk reader");
  close(p.s);
  bool ok = true;
  for (size_t at = 0; at < bytes;) {
    size_t n = bytes - at;
    if (n > sizeof(b)) n = sizeof(b);
    for (size_t i = 0; i < n; ++i) b[i] = pattern(at + i, 29);
    if (!sendall(p.c, b, n)) { ok = false; break; }
    at += n;
  }
  ok &= shutdown(p.c, SHUT_WR) == 0;
  size_t at = 0;
  while (at < bytes) {
    size_t want = bytes - at;
    if (want > 613) want = 613;
    ssize_t n = recv(p.c, b, want, 0);
    if (n <= 0) { ok = false; break; }
    for (ssize_t i = 0; i < n; ++i) ok &= b[i] == pattern(at + i, 83);
    at += n;
  }
  ok &= recv(p.c, b, 1, 0) == 0;
  close(p.c);
  check(child_ok(child) && ok && at == bytes, "large bidirectional stream, partial I/O, and FIN ordering");
}

static void teardown() {
  puts("[7] half-close, EOF, urgent data, and reset");
  Pair p = pair();
  char b[32]{};
  need(sendall(p.c, "tail", 4) && shutdown(p.c, SHUT_WR) == 0, "half-close after queued data");
  check(recv(p.s, b, sizeof(b), MSG_WAITALL) == 4 && !memcmp(b, "tail", 4), "FIN makes WAITALL return short data");
  check(recv(p.s, b, 1, 0) == 0 && recv(p.s, b, 1, MSG_DONTWAIT) == 0, "EOF persists across reads");
  check(ready(p.s, IN | RDHUP), "EOF is poll-readable");
  check(FAILS(send(p.c, "x", 1, MSG_NOSIGNAL), EPIPE), "send after SHUT_WR returns EPIPE");
  need(sendall(p.s, "reply", 5) && recvall(p.c, b, 5) && !memcmp(b, "reply", 5), "half-close preserves reverse direction");
  check(shutdown(p.s, SHUT_WR) == 0 && recv(p.c, b, 1, 0) == 0, "reverse FIN completes graceful close");
  dispose(p);

  p = pair();
  need(sendall(p.c, "last", 4) && close(p.c) == 0, "close sender with queued data");
  check(recvall(p.s, b, 4) && !memcmp(b, "last", 4) && recv(p.s, b, 1, 0) == 0, "close delivers data before EOF");
  close(p.s);

  p = pair();
  need(send(p.c, "!", 1, MSG_OOB | MSG_NOSIGNAL) == 1, "send TCP urgent byte");
  need(ready(p.s, PRI), "urgent byte signals POLLPRI");
  check(recv(p.s, b, 1, MSG_OOB | MSG_PEEK) == 1 && b[0] == '!' &&
        recv(p.s, b, 1, MSG_OOB) == 1 && b[0] == '!', "peek and consume urgent byte");
  check(sendall(p.c, "normal", 6) && recvall(p.s, b, 6) && !memcmp(b, "normal", 6), "urgent byte excluded from normal stream");
  dispose(p);

  p = pair();
  linger abortive{1, 0};
  need(setsockopt(p.s, SOL_SOCKET, SO_LINGER, &abortive, sizeof(abortive)) == 0 && close(p.s) == 0,
       "abortive close with SO_LINGER zero");
  check(FAILS(recv(p.c, b, 1, 0), ECONNRESET), "peer receives ECONNRESET");
  close(p.c);
}

int main() {
  binding();
  routing();
  handshake();
  streams();
  multiplex();
  bulk();
  teardown();
  puts(failures ? "some checks failed" : "done");
  return failures ? 1 : 0;
}
