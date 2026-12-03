#pragma once

#include <cstdint>

#include "async/sync.h"
#include "lib/shared.h"

namespace impl {
struct TCB;
class OpenFile;
} // namespace impl

namespace Net {

sync<int64_t> socket_syscall(impl::TCB *t);

sync<int64_t> socket_read(StrongRef<impl::OpenFile> file, char *user_buf, uint64_t len);
sync<int64_t> socket_write(StrongRef<impl::OpenFile> file, const char *user_buf, uint64_t len);

} // namespace Net
