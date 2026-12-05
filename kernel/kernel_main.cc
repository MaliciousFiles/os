/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

// Kernel-side tests may override this entry

#include "async/async.h"
#include "lib/debug.h"
#include "filesystem/ext2.h"
#include "lib/handle_queue.h"
#include "kernel_main.h"
#include "filesystem/vfs.h"
#include "io/devices.h"
#include "machine/machine.h"
#include "structures/pcb.h"
#include "lib/print.h"
#include "filesystem/ramdisk.h"
#include "lib/shared.h"
#include "filesystem/vfs.h"
#include "filesystem/procfs.h"
#include "io/ps2.h"
#include "machine/ioapic.h"

#include "net/virtio_driver.h"

namespace impl { StrongRef<Ext2> fs; StrongRef<AC97Driver> ac97; }

using namespace impl;

async<void> kernel_main() {
    IOAPIC::init(PA{IOAPIC::Q35_BASE}, 0);
    PS2::start_interrupts();
    ac97 = StrongRef<AC97Driver>::make();
    const bool audio_ready = co_await ac97->initialize();

    StrongRef<BlockIO> ide{new RamDisk(0)};
    Net::virtio_net_init();
    fs = co_await Ext2::mount(ide);
    vfs::init();
    devices::init();
    procfs::init();

    if ((co_await fs->find(fs->root, "tmp")).error == Syscall::ENOENT) {
        char tmp[] = "tmp";
        auto made = co_await fs->create(fs->root, tmp, 01777, Ext2Inode::Directory, true);
        if (made.error != 0) KPRINT("no /tmp: error ?\n", Dec(-made.error));
    }

    StrongRef<Node> init = (co_await fs->find(fs->root, "/sbin/init")).file;
    ASSERT(init != nullptr);

    StrongRef<TCB> thread = co_await PCB::create(init, PROCESS_STACK_SIZE);
    ASSERT(thread != nullptr);
    // create leaves init as this core's thread; kernel_main's own waits
    // (e.g. the AC97 drain after init exits) must not be owned by it
    CCB::current()->current_thread = nullptr;
    StrongRef<PCB> process = thread->process;
    ASSERT(process != nullptr);

    // setup /sbin/init's fd 0, 1, 2
    StrongRef<OpenFile> COM2{new ConsoleFile{false}};
    process->fd_table.open(COM2, false); // fd 0 <- test.in
    process->fd_table.dup(0, 1, false); // fd 1 -> test.out
    process->fd_table.open(StrongRef<OpenFile>{new ConsoleFile{true}}, false); // fd 2 -> test.debug

    thread_queue.add(thread);
    thread = nullptr;

    uint64_t exit_code = co_await process->exit_code;

    KPRINT("init exited: ?\n", Dec(exit_code));
    co_await fs->flush();

    if (audio_ready) {
        if (co_await ac97->drainDMA()) {
            if (ac97->completion_count() != 0)
                co_await impl::sleep_until(rdtsc() + Sys::tsc_hz / 10);
        } else {
            KPRINT("AC97: DMA did not drain before shutdown\n");
        }
    }

    mark_system_done();
}
