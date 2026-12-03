/*
 * AF_UNIX, SOCK_STREAM, from socketpair: two connected ends, each one's
 * writes are the other's reads. Java makes one of these before it opens any
 * network connection (its selector's wakeup channel).
 *
 * Named sockets reuse the same stream queues: abstract names are length-aware,
 * pathname names resolve to actual ext2 socket inodes.
 */

#include "async/event.h"
#include "net/byte_queue.h"
#include "net/socket.h"
#include "syscall.h"
#include "kernel_main.h"
#include "structures/ccb.h"

namespace Net {

namespace {

SpinLock unix_lock; // namespace, listener queues, and connection publication
class UnixStreamSocket;
UnixStreamSocket *bound_sockets = nullptr;

class UnixStreamSocket final : public SocketFile {
  // What both ends share. Queue i holds the bytes waiting for end i to read
  // them (end 1 - i wrote them).
  struct Pair {
    SpinLock lock;
    ByteQueue queue[2];
    Event has_data[2];  // queue i got bytes, or its reader should stop waiting
    Event has_space[2]; // queue i lost bytes, or its writer should stop waiting
    bool read_shut[2]{};  // end i reads no more (SHUT_RD, or closed)
    bool write_shut[2]{}; // end i writes no more (SHUT_WR, or closed)
    UnixStreamSocket *end[2]{}; // the ends still open, for poll notifications
  };

  StrongRef<Pair> pair;
  int me = 0;
  SockAddr local_name = unix_unnamed(), peer_name = unix_unnamed();
  StrongRef<Node> inode;
  UnixStreamSocket *bound_next = nullptr;
  bool registered = false, accepting = false, binding = false, closed = false;
  uint32_t backlog = 0, queued = 0;
  StrongRef<impl::OpenFile> accept_head, accept_tail, accept_next;
  Event connections, accept_space;

  UnixStreamSocket() : SocketFile(AF_UNIX, SOCK_STREAM, 0) {}

  UnixStreamSocket(StrongRef<Pair> pair, int me) : SocketFile(AF_UNIX, SOCK_STREAM, 0), pair(pair), me(me) {}

  int peer() const { return 1 - me; }

  StrongRef<Pair> connected_pair() {
    LockGuard g{unix_lock};
    return pair;
  }

  static int64_t normalize(const SockAddr &addr, SockAddr &out) {
    if (addr.family() != AF_UNIX) return Syscall::EAFNOSUPPORT;
    if (addr.len <= 2 || addr.len > 110) return Syscall::EINVAL;
    out = addr;
    if (addr.bytes[2]) {
      uint32_t n = 2;
      while (n < addr.len && addr.bytes[n]) ++n;
      out.len = n + 1;
      out.bytes[n] = 0;
    }
    return 0;
  }

  static bool matches(const UnixStreamSocket &s, const SockAddr &addr, const StrongRef<Node> &node) {
    if (addr.bytes[2]) return s.inode != nullptr && node != nullptr &&
        s.inode->ext2 == node->ext2 && s.inode->number == node->number;
    if (s.local_name.len != addr.len) return false;
    for (uint32_t i = 0; i < addr.len; ++i) if (s.local_name.bytes[i] != addr.bytes[i]) return false;
    return true;
  }

  void close_socket() {
    if (__atomic_load_n(&closed, __ATOMIC_ACQUIRE)) return;
    StrongRef<impl::OpenFile> children;
    StrongRef<Pair> connection;
    {
      LockGuard g{unix_lock};
      if (closed) return;
      __atomic_store_n(&closed, true, __ATOMIC_RELEASE); accepting = false;
      if (registered) {
        auto **p = &bound_sockets;
        while (*p && *p != this) p = &(*p)->bound_next;
        if (*p) *p = bound_next;
        registered = false;
      }
      children = accept_head;
      accept_head = accept_tail = nullptr;
      connection = pair;
      connections.trigger(); accept_space.trigger();
    }
    // Drop queued children outside the namespace lock (their destructors use it).
    while (children != nullptr) {
      auto *s = static_cast<UnixStreamSocket *>(children.operator->());
      auto next = s->accept_next;
      s->accept_next = nullptr;
      children = next;
    }
    if (connection == nullptr) return;
    Pair &p = *connection.operator->();
    LockGuard g{p.lock};
    p.end[me] = nullptr;
    p.read_shut[me] = p.write_shut[me] = true;
    p.queue[me].clear();
    p.has_data[peer()].trigger(); p.has_space[me].trigger();
    notify_locked(p);
  }

  // What poll reports for end i. The pair's lock is held.
  static uint32_t mask_locked(const Pair &p, int i) {
    int other = 1 - i;
    bool eof = p.write_shut[other] || p.read_shut[i];
    bool write_fails = p.write_shut[i] || p.read_shut[other];
    uint32_t mask = 0;
    if (!p.queue[i].empty() || eof) mask |= Poll::IN | Poll::RDNORM;
    if (p.write_shut[other]) mask |= Poll::RDHUP;
    if (write_fails || p.queue[other].space() > 0) mask |= Poll::OUT | Poll::WRNORM;
    if (eof && write_fails) mask |= Poll::HUP;
    return mask;
  }

  // Tells both ends' pollers their readiness may have changed. The pair's
  // lock is held.
  static void notify_locked(Pair &p) {
    for (int i = 0; i < 2; i++) {
      if (p.end[i]) p.end[i]->poll_queue.notify(mask_locked(p, i));
    }
  }

public:
  static int64_t create(int type, int protocol, StrongRef<impl::OpenFile> &out) {
    if (type != SOCK_STREAM || protocol) return Syscall::EPROTONOSUPPORT;
    out = StrongRef<impl::OpenFile>{new UnixStreamSocket};
    return 0;
  }

  sync<int64_t> bind(const SockAddr &addr) override {
    SockAddr normalized;
    if (auto error = normalize(addr, normalized)) co_return error;
    {
      LockGuard g{unix_lock};
      if (binding || registered || closed || pair != nullptr || accepting) co_return Syscall::EINVAL;
      binding = true;
    }
    struct BindingGuard {
      UnixStreamSocket *socket;
      ~BindingGuard() { LockGuard g{unix_lock}; socket->binding = false; }
    } guard{this};
    StrongRef<Node> node;
    if (normalized.bytes[2]) {
      auto *t = impl::CCB::current()->current_thread;
      auto result = co_await impl::fs->create(t->process->get_cwd(), (char *)normalized.bytes + 2,
                                             0777, Ext2Inode::UnixSocket, true);
      if (result.error) co_return result.error == Syscall::EEXIST ? Syscall::EADDRINUSE : result.error;
      node = result.file;
    }
    LockGuard g{unix_lock};
    if (closed) co_return Syscall::EINVAL;
    for (auto *s = bound_sockets; s; s = s->bound_next)
      if (matches(*s, normalized, node)) co_return Syscall::EADDRINUSE;
    local_name = normalized; inode = node;
    registered = true; bound_next = bound_sockets; bound_sockets = this;
    co_return 0;
  }

  int64_t listen(int count) override {
    LockGuard g{unix_lock};
    if (!registered || binding || closed || pair != nullptr) return Syscall::EINVAL;
    backlog = std::min<uint32_t>(std::max(count, 1), 128);
    accepting = true;
    accept_space.trigger();
    return 0;
  }

  sync<int64_t> connect(const SockAddr &addr, bool nonblock) override {
    SockAddr normalized;
    if (auto error = normalize(addr, normalized)) co_return error;
    StrongRef<Node> node;
    if (normalized.bytes[2]) {
      auto *t = impl::CCB::current()->current_thread;
      auto result = co_await impl::fs->find(t->process->get_cwd(), (char *)normalized.bytes + 2);
      if (result.error) co_return result.error;
      if (((co_await result.file->inode.readonly()).data().mode & 0xF000) != Ext2Inode::UnixSocket)
        co_return Syscall::ECONNREFUSED;
      node = result.file;
    }
    LockGuard g{unix_lock};
    if (pair != nullptr) co_return Syscall::EISCONN;
    if (closed || accepting || binding) co_return Syscall::EINVAL;
    StrongRef<impl::OpenFile> listener;
    for (auto *s = bound_sockets; s; s = s->bound_next) {
      if (matches(*s, normalized, node)) { listener = StrongRef<impl::OpenFile>{s->self}; break; }
    }
    if (listener == nullptr) co_return Syscall::ECONNREFUSED;
    auto *l = static_cast<UnixStreamSocket *>(listener.operator->());
    while (l->accepting && l->queued >= l->backlog) {
      if (nonblock) co_return Syscall::EAGAIN; // Linux AF_UNIX, unlike TCP
      co_await l->accept_space.wait(unix_lock);
      if (impl::current_thread_dead()) co_return Syscall::EINTR;
      if (pair != nullptr) co_return Syscall::EISCONN;
    }
    if (!l->accepting || closed) co_return Syscall::ECONNREFUSED;
    StrongRef<Pair> p{new Pair};
    auto *child = new UnixStreamSocket{p, 1};
    StrongRef<impl::OpenFile> ref{child};
    child->self = WeakRef{ref};
    { LockGuard options_guard{l->options_lock}; child->options = l->options; }
    child->local_name = l->local_name; child->peer_name = local_name;
    pair = p; me = 0; peer_name = l->local_name;
    p->end[0] = this; p->end[1] = child;
    if (l->accept_tail != nullptr)
      static_cast<UnixStreamSocket *>(l->accept_tail.operator->())->accept_next = ref;
    else l->accept_head = ref;
    l->accept_tail = ref; ++l->queued;
    l->connections.trigger(); l->poll_queue.notify(Poll::IN | Poll::RDNORM);
    poll_queue.notify(Poll::OUT | Poll::WRNORM);
    co_return 0;
  }

  sync<int64_t> accept(StrongRef<impl::OpenFile> &out, SockAddr *addr, bool nonblock) override {
    LockGuard g{unix_lock};
    while (accept_head == nullptr) {
      if (!accepting) co_return Syscall::EINVAL;
      if (nonblock) co_return Syscall::EAGAIN;
      co_await connections.wait(unix_lock);
      if (impl::current_thread_dead()) co_return Syscall::EINTR;
    }
    out = accept_head;
    auto *s = static_cast<UnixStreamSocket *>(out.operator->());
    accept_head = s->accept_next; s->accept_next = nullptr;
    if (accept_head == nullptr) accept_tail = nullptr;
    --queued;
    if (addr) *addr = s->peer_name;
    accept_space.trigger();
    poll_queue.notify(accept_head != nullptr ? Poll::IN | Poll::RDNORM : 0);
    co_return 0;
  }

  static int64_t create_pair(int type, int protocol, StrongRef<impl::OpenFile> &a, StrongRef<impl::OpenFile> &b) {
    if (type != SOCK_STREAM) return Syscall::EPROTONOSUPPORT;
    if (protocol != 0) return Syscall::EPROTONOSUPPORT;
    StrongRef<Pair> pair{new Pair};
    auto *end0 = new UnixStreamSocket{pair, 0};
    auto *end1 = new UnixStreamSocket{pair, 1};
    pair->end[0] = end0;
    pair->end[1] = end1;
    a = StrongRef<impl::OpenFile>{end0};
    b = StrongRef<impl::OpenFile>{end1};
    return 0;
  }

  ~UnixStreamSocket() override { close_socket(); }
  sync<void> close_cleanup() override { close_socket(); co_return; }

  uint32_t poll_mask() override {
    auto connection = connected_pair();
    if (connection == nullptr) {
      LockGuard g{unix_lock};
      return accepting ? (accept_head != nullptr ? Poll::IN | Poll::RDNORM : 0) : Poll::HUP;
    }
    Pair &p = *connection.operator->();
    LockGuard g{p.lock};
    return mask_locked(p, me);
  }

  sync<int64_t> sendto(const IoBuffer &data, uint64_t len, int flags, const SockAddr *dest) override {
    if (dest) co_return Syscall::EISCONN; // like Linux: a socketpair end is always connected
    auto connection = connected_pair();
    if (connection == nullptr) co_return Syscall::ENOTCONN;
    Pair &p = *connection.operator->();
    ByteQueue &q = p.queue[peer()];
    uint64_t sent = 0;
    LockGuard g{p.lock};
    while (sent < len) {
      if (p.write_shut[me] || p.read_shut[peer()]) co_return sent ? int64_t(sent) : Syscall::EPIPE;
      if (q.space() == 0) {
        if (flags & MSG_DONTWAIT) co_return sent ? int64_t(sent) : Syscall::EAGAIN;
        co_await p.has_space[peer()].wait(p.lock);
        if (impl::current_thread_dead()) co_return sent ? int64_t(sent) : Syscall::EINTR;
        continue;
      }
      sent += q.append(len - sent, [&data, at = sent](char *dst, uint64_t n) mutable {
        data.read(at, dst, n);
        at += n;
      });
      p.has_data[peer()].trigger();
      notify_locked(p);
    }
    co_return int64_t(sent);
  }

  sync<int64_t> recvfrom(IoBuffer &data, uint64_t len, int flags, SockAddr *src) override {
    auto connection = connected_pair();
    if (connection == nullptr) co_return Syscall::ENOTCONN;
    Pair &p = *connection.operator->();
    ByteQueue &q = p.queue[me];
    LockGuard g{p.lock};
    while (q.empty()) {
      if (len == 0 || p.write_shut[peer()] || p.read_shut[me]) co_return 0;
      if (flags & MSG_DONTWAIT) co_return Syscall::EAGAIN;
      co_await p.has_data[me].wait(p.lock);
      if (impl::current_thread_dead()) co_return Syscall::EINTR;
    }
    uint64_t n = q.peek(0, len, [&data, at = uint64_t(0)](const char *bytes, uint64_t count) mutable {
      data.write(at, bytes, count);
      at += count;
    });
    if (!(flags & MSG_PEEK)) {
      q.discard(n);
      p.has_space[me].trigger();
      notify_locked(p);
    }
    if (src) *src = unix_unnamed();
    co_return int64_t(n);
  }

  int64_t shutdown(int how) override {
    if (how != SHUT_RD && how != SHUT_WR && how != SHUT_RDWR) return Syscall::EINVAL;
    auto connection = connected_pair();
    if (connection == nullptr) return Syscall::ENOTCONN;
    Pair &p = *connection.operator->();
    LockGuard g{p.lock};
    if (how != SHUT_WR) {
      p.read_shut[me] = true;
      p.has_data[me].trigger();  // our readers see the end
      p.has_space[me].trigger(); // the peer's writers fail
    }
    if (how != SHUT_RD) {
      p.write_shut[me] = true;
      p.has_data[peer()].trigger();  // the peer's readers see the end
      p.has_space[peer()].trigger(); // our writers fail
    }
    notify_locked(p);
    return 0;
  }

  int64_t getsockname(SockAddr &out) override {
    LockGuard g{unix_lock};
    out = local_name;
    return 0;
  }

  int64_t getpeername(SockAddr &out) override {
    LockGuard g{unix_lock};
    if (pair == nullptr) return Syscall::ENOTCONN;
    out = peer_name;
    return 0;
  }

  int64_t getsockopt(int level, int name, uint8_t *value, uint32_t &len) override {
    if (level == SOL_SOCKET && name == SO_ACCEPTCONN) {
      LockGuard g{unix_lock};
      return get_int(accepting, value, len);
    }
    return SocketFile::getsockopt(level, name, value, len);
  }
};

[[maybe_unused]] const RegisterSocketType unix_stream{AF_UNIX, SOCK_STREAM, UnixStreamSocket::create, UnixStreamSocket::create_pair};

} // namespace

} // namespace Net
