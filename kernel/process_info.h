#pragma once

#include "async/sync.h"

namespace impl { struct TCB; }
sync<uint64_t> process_info(impl::TCB *thread);
