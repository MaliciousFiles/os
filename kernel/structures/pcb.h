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

#pragma once

#include <algorithm>
#include <utility>

#include "async/atomic.h"
#include "async/future.h"
#include "async/mutex.h"
#include "io/audio_user_io.h"
#include "io/playback_state.h"
#include "lib/shared.h"
#include "async/spin_lock.h"
#include "machine/user_context.h"
#include "syscall.h"
#include "system_main.h"
#include <cstdint>

#include "ccb.h"
#include "elf.h"
#include "async/interruptible.h"
#include "async/poll_queue.h"
#include "io/audio_abi.h"
#include "io/console.h"
#include "io/open_file.h"
#include "filesystem/vfs.h"
#include "memory/vmm.h"
#include "io/ac97.h"
#include "io/ps2.h"

namespace impl
{
class AddressSpace;
struct TCB;
bool current_thread_dead();
bool current_signal_pending();

void spawn_close_cleanup(StrongRef<OpenFile> f);

class InputFile : public OpenFile {
public:
    explicit InputFile(bool nonblocking) : OpenFile(INPUT, true, false) {
        set_nonblocking(nonblocking);
        PS2::add_listener(&poll_queue);
    }

    ~InputFile() override { PS2::remove_listener(&poll_queue); }

    uint32_t poll_mask() override { return PS2::events_ready() ? Poll::IN | Poll::RDNORM : 0; }

    sync<int64_t> read(char *buf, uint64_t len) override {
        co_return int64_t(co_await PS2::read_events(buf, len, is_nonblocking()));
    }
};

class SeekingFile : public OpenFile {
    Mutex<uint64_t> cursor{0};

    sync<void> touch_atime() {
        if (status() & Syscall::O_NOATIME) co_return;
        co_await file->edit_inode([] (Ext2Inode& inode) {
            inode.atime = std::max(inode.atime, Sys::unix_time());
        });
    }

    sync<void> touch_mtime() {
        co_await file->edit_inode([] (Ext2Inode& inode) {
            uint32_t now = Sys::unix_time();
            inode.mtime = std::max(inode.mtime, now);
            inode.ctime = std::max(inode.ctime, now);
        });
    }

public:
    const StrongRef<Node> file;
    SeekingFile(StrongRef<Node> file, bool rd, bool wr, uint32_t status)
        : OpenFile(SEEKING, rd, wr, status), file(file) {}

    bool fill_reads() const override { return true; }
    StrongRef<Node> node() override { return file; }

    sync<int64_t> seek(int64_t offset, uint64_t whence) override {
        auto proof = co_await cursor;

        int64_t target;
        switch (whence) {
            case Syscall::SEEK_SET: target = offset; break;
            case Syscall::SEEK_CUR:
                if (__builtin_add_overflow(proof.data(), offset, &target)) co_return Syscall::EOVERFLOW;
                break;
            case Syscall::SEEK_END:
                if (__builtin_add_overflow(co_await file->size_in_bytes(), offset, &target)) co_return Syscall::EOVERFLOW;
                break;
            default: co_return Syscall::EINVAL;
        }
        if (target < 0) co_return Syscall::EINVAL;

        proof.data() = target;
        co_return target;
    }

    sync<int64_t> read(char *buf, uint64_t len) override {
        if (co_await file->is_dir()) co_return Syscall::EISDIR;
        co_await touch_atime();

        auto proof = co_await cursor;
        if (proof.data() >= UINT32_MAX) co_return 0;
        uint64_t read = co_await file->read_all(proof.data(), std::min<uint64_t>(len, UINT32_MAX - proof.data()), buf);
        proof.data() += read;

        co_return read;
    }

    sync<int64_t> write_user(const char *buf, uint64_t len) override {
        auto proof = co_await file->write_lock;
        co_return co_await OpenFile::write_user(buf, len);
    }

    sync<int64_t> write(const char *buf, uint64_t len) override {
        auto proof = co_await cursor;
        uint64_t offset = proof.data();
        if (status() & Syscall::O_APPEND) offset = co_await file->size_in_bytes();
        if (offset >= UINT32_MAX) co_return Syscall::EFBIG;
        int64_t written = co_await file->write_all(offset, std::min<uint64_t>(len, UINT32_MAX - offset), buf);
        if (written > 0) {
            proof.data() = offset + written;
            co_await touch_mtime();
        }

        co_return written;
    }

    sync<int64_t> pread(char *buf, uint64_t len, uint64_t offset) override {
        if (co_await file->is_dir()) co_return Syscall::EISDIR;
        co_await touch_atime();
        if (offset >= UINT32_MAX) co_return 0;
        co_return co_await file->read_all(offset, std::min<uint64_t>(len, UINT32_MAX - offset), buf);
    }

    sync<int64_t> pwrite(const char *buf, uint64_t len, uint64_t offset) override {
        auto proof = co_await file->write_lock;
        if (status() & Syscall::O_APPEND) offset = co_await file->size_in_bytes();
        if (offset >= UINT32_MAX) co_return Syscall::EFBIG;
        int64_t written = co_await file->write_all(offset, std::min<uint64_t>(len, UINT32_MAX - offset), buf);
        if (written > 0) co_await touch_mtime();
        co_return written;
    }

    sync<int64_t> ioctl(uint64_t cmd, uint64_t arg) override {
        if (cmd != Syscall::FIONREAD || co_await file->is_dir()) co_return Syscall::ENOTTY;
        uint64_t position = (co_await cursor).data();
        uint64_t size = co_await file->size_in_bytes();
        int count = position < size ? int(std::min<uint64_t>(size - position, INT32_MAX)) : 0;
        co_return Syscall::copy_to_user((void*)arg, &count, sizeof(count)) ? 0 : Syscall::EFAULT;
    }

    sync<int64_t> mmap(void *addr, uint64_t length, int prot, int flags, uint64_t offset) override {
        if (!rd) co_return Syscall::EACCES;
        if (co_await file->is_dir()) co_return Syscall::ENODEV;
        if ((flags & VMM::MAP_SHARED) && (prot & VMM::PROT_WRITE) && !wr) co_return Syscall::EACCES;
        if ((flags & VMM::MAP_SHARED) && !wr) flags |= VMM::VMA_DENY_WRITE;
        bool collision = false;
        void *p = co_await VMM::mmap(addr, length, prot, flags, file, offset, &collision);
        if (collision) co_return Syscall::EEXIST;
        if (p == VMM::MAP_FAILED) co_return Syscall::EINVAL;
        co_return (int64_t)(uintptr_t)p;
    }

    sync<int64_t> stat(FileStat &out) override {
        co_return co_await vfs::stat(vfs::Location{file, {}}, out);
    }

    sync<int64_t> getdents(char *buf, uint64_t len) override {
        auto proof = co_await cursor;
        co_return co_await vfs::getdents(vfs::Location{file, {}}, proof.data(), buf, len);
    }

    sync<int64_t> fsync() override {
        auto proof = co_await file->write_lock;
        int64_t result = co_await VMM::flush_file(file);
        co_await file->ext2->flush();
        co_return result;
    }

    sync<int64_t> truncate(uint64_t length) override {
        if (!wr || !co_await file->is_file()) co_return Syscall::EINVAL;
        if (length > UINT32_MAX) co_return Syscall::EFBIG;
        co_await VMM::truncate_file(file, uint32_t(length));
        co_return 0;
    }
};

class ConsoleFile : public OpenFile {
    bool debug;
public:
    ConsoleFile(bool debug) : OpenFile(CONSOLE, !debug, true), debug(debug) {}

    uint32_t mode() const override { return Syscall::S_IFCHR | 0620; }

    sync<int64_t> read(char *buf, uint64_t len) override {
        if (debug) co_return Syscall::EINVAL;
        if (len == 0) co_return 0;
        int ch;
        if (nonblocking()) {
            ch = co_await Console::try_getch();
            if (ch < 0) co_return Syscall::EAGAIN;
        } else {
            ch = co_await Console::getch();
        }
        if (ch == '\4') co_return 0;
        buf[0] = char(ch);
        co_return 1;
    }

    sync<int64_t> write(const char *buf, uint64_t len) override {
        if (debug) {
            print_lock();
            for (uint64_t i = 0; i < len; i++) putch(buf[i]);
            print_unlock();
        } else co_await Console::write(buf, len);

        co_return len;
    }

    sync<int64_t> ioctl(uint64_t cmd, uint64_t arg) override {
        struct Termios { uint32_t iflag, oflag, cflag, lflag; uint8_t line; uint8_t cc[19]; };
        static_assert(sizeof(Termios) == 36);
        struct Winsize { uint16_t rows, cols, xpixel, ypixel; };

        switch (cmd) {
        case Syscall::TCGETS: {
            Termios t{};
            t.cflag = 0000017 | 0000060 | 0000200;
            co_return Syscall::copy_to_user((void*)arg, &t, sizeof(t)) ? 0 : Syscall::EFAULT;
        }
        case Syscall::TCSETS:
        case Syscall::TCSETSW:
        case Syscall::TCSETSF: {
            Termios t;
            co_return Syscall::copy_from_user(&t, (void*)arg, sizeof(t)) ? 0 : Syscall::EFAULT;
        }
        case Syscall::TIOCGWINSZ: {
            Winsize w{24, 80, 0, 0};
            co_return Syscall::copy_to_user((void*)arg, &w, sizeof(w)) ? 0 : Syscall::EFAULT;
        }
        case Syscall::FIONREAD: {
            int count = !debug && Console::readable() ? 1 : 0;
            co_return Syscall::copy_to_user((void*)arg, &count, sizeof(count)) ? 0 : Syscall::EFAULT;
        }
        default:
            co_return Syscall::ENOTTY;
        }
    }

    uint32_t poll_mask() override {
        uint32_t ready = Poll::OUT | Poll::WRNORM;
        if (!debug && Console::readable()) ready |= Poll::IN | Poll::RDNORM;
        return ready;
    }
};

class AudioFile : public OpenFile {
    StrongRef<PlaybackState> playback_;
    StrongRef<AC97Driver> hardware_;
    BlockingLock writer_lock_;

    SpinLock lifecycle_lock_;
    bool closed_ = false;

    sync<void> close_cleanup() override {
        LockGuard g{lifecycle_lock_};
        closed_ = true;
        playback_->stop();
        co_return;
    }

public:
    explicit AudioFile(StrongRef<PlaybackState> playback)
            : AudioFile(playback, {}) {}

    AudioFile(StrongRef<PlaybackState> playback, StrongRef<AC97Driver> hardware)
            : OpenFile(AUDIO, false, true), playback_(playback), hardware_(hardware) {
        ASSERT(playback_ != nullptr);
    }

    AudioABI::Info get_info() {
        LockGuard g{lifecycle_lock_};
        const auto current = playback_->snapshot();

        AudioABI::Info info{};

        info.version = AudioABI::VERSION;
        info.struct_bytes = sizeof(info);

        info.sample_rate = 48000;
        info.channels = 2;
        info.sample_format = AudioABI::FORMAT_S16_LE;
        info.frame_bytes = sizeof(PlaybackState::PCMFrame);

        info.capacity_frames = current.capacity_frames;
        info.reserved_frames = current.reserved_frames;
        info.generation = current.generation;

        switch (current.phase) {
        case PlaybackState::Phase::ACCEPTING:
            info.state = AudioABI::STATE_ACCEPTING;
            break;
        case PlaybackState::Phase::STOPPED:
            info.state = AudioABI::STATE_STOPPED;
            break;
        case PlaybackState::Phase::FAILED:
            info.state = AudioABI::STATE_FAILED;
            break;
        }

        if (hardware_ == nullptr)
            info.flags |= AudioABI::FLAG_SOFTWARE_ONLY;
        if (closed_)
            info.flags |= AudioABI::FLAG_CLOSED;

        return info;
    }

    sync<int64_t> read(char *, uint64_t) override {
        co_return Syscall::EBADF;
    }

    sync<int64_t> ioctl(uint64_t request, uint64_t argument) override {
        switch (request) {
        case AudioABI::GET_INFO_V1: {
            if (current_thread_dead()) co_return Syscall::ESRCH;
            const auto info = get_info();
            if (!Syscall::copy_to_user((void *)argument, &info, sizeof(info)))
                co_return Syscall::EFAULT;
            if (current_thread_dead()) co_return Syscall::ESRCH;
            co_return 0;
        }
        case AudioABI::STOP:
            stop();
            co_return 0;
        default:
            co_return Syscall::ENOTTY;
        }
    }

    sync<int64_t> write_user(const char *user_src, uint64_t byte_count) override {
        if (byte_count == 0)
            co_return 0;

        uint64_t gen;
        {
            LockGuard g{lifecycle_lock_};
            if (closed_)
                co_return static_cast<uint64_t>(Syscall::EPIPE);
            gen = playback_->snapshot().generation;
        }

        auto writer = co_await writer_lock_;

        {
            LockGuard g{lifecycle_lock_};
            if (closed_)
                co_return static_cast<uint64_t>(Syscall::EPIPE);
        }

        const int64_t res = co_await audio_write_from_user(
                *playback_.operator->(), gen, user_src, byte_count);
        if (res <= 0 || hardware_ == nullptr)
            co_return static_cast<uint64_t>(res);

        PlaybackState::ConsumerBuffer period;
        if (!playback_->try_take_ready(period))
            co_return static_cast<uint64_t>(Syscall::EPIPE);

        const bool submitted = co_await hardware_->submitAudio(
                reinterpret_cast<const int16_t *>(period.data), period.frame_count);
        const bool completed = playback_->complete_period(period.ticket);
        ASSERT(completed);

        if (!submitted) {
            playback_->fail(gen);
            co_return static_cast<uint64_t>(Syscall::EIO);
        }

        co_return static_cast<uint64_t>(res);
    }

    void stop() {
        LockGuard g{lifecycle_lock_};
        playback_->stop();
    }

    bool rearm_after_quiesce() {
        LockGuard g{lifecycle_lock_};
        if (closed_)
            return false;
        return playback_->rearm_after_quiesce();
    }

    PlaybackState::Snapshot snapshot() { return playback_->snapshot(); }
};

struct PipePage {
    PipePage *next;
    PPN page;
    uint64_t readOffset = 0;
    uint64_t writeOffset = 0;
};

class PipeFile : public OpenFile {
    static constexpr uint16_t PIPE_CAPACITY = 16; // in pages
    static constexpr uint64_t PIPE_BUF = 256; // atomic writes

    struct State {
        SpinLock lock;
        bool reading = false;
        SignalEvent readable, writable, readers;
        PipePage *head = nullptr, *tail = nullptr;
        uint64_t pages = 0;
        bool reader = true, writer = true;
        PipeFile* read_write_ends[2] = {nullptr, nullptr};

        bool has_room(uint64_t bytes) const {
            return pages < PIPE_CAPACITY || (tail != nullptr && FRAME_SIZE - tail->writeOffset >= bytes);
        }
        uint64_t buffered() const {
            uint64_t n = 0;
            for (auto *p = head; p; p = p->next) n += p->writeOffset - p->readOffset;
            return n;
        }

        ~State() {
            while (head) {
                auto *old = head;
                head = head->next;
                physMem.free(old->page);
                delete old;
            }
        }
    };
    StrongRef<State> state;
    bool endpoint_closed = false; // state->lock

    static uint32_t ready_bitmask(State &s, bool read_pipe) {
      if (read_pipe) return (!s.writer ? Poll::HUP : 0) | (s.head ? Poll::IN | Poll::RDNORM : 0);
      if (s.pages >= PIPE_CAPACITY && !(s.tail && FRAME_SIZE - s.tail->writeOffset >= PIPE_BUF)) {
        return !s.reader ? Poll::ERR : 0;
      } else {
        return Poll::OUT | Poll::WRNORM | (!s.reader ? Poll::ERR : 0);
      }
    }

    static void notify_read_and_write_ends(State &s) {
      if (s.read_write_ends[0]) s.read_write_ends[0]->poll_queue.notify(ready_bitmask(s, true));
      if (s.read_write_ends[1]) s.read_write_ends[1]->poll_queue.notify(ready_bitmask(s, false));
    }

    PipeFile(StrongRef<State> state, bool read, uint32_t status) : OpenFile(PIPE, read, !read, status), state(state) {}

public:
  uint32_t poll_mask() override {
    LockGuard g{state->lock};
    return ready_bitmask(*state.operator->(), rd);
  }
    void close_endpoint() {
        LockGuard g{state->lock};
        if (endpoint_closed) return;
        endpoint_closed = true;
        State &s = *state.operator->();
        s.read_write_ends[rd ? 0 : 1] = nullptr;
        if (rd) {
            state->reader = false;
            state->writable.trigger();
        } else {
            state->writer = false;
            state->readable.trigger();
        }
        notify_read_and_write_ends(s);
    }
    ~PipeFile() override { close_endpoint(); }
    sync<void> close_cleanup() override { close_endpoint(); co_return; }

    static std::pair<StrongRef<OpenFile>, StrongRef<OpenFile>> create(uint32_t status = 0) {
        StrongRef state{new State};
        auto *read = new PipeFile{state, true, status}, *write = new PipeFile{state, false, status};
        state->read_write_ends[0] = read; state->read_write_ends[1] = write;
        return {StrongRef<OpenFile>{read}, StrongRef<OpenFile>{write}};
    }

    uint32_t mode() const override { return Syscall::S_IFIFO | 0600; }

    sync<int64_t> read_user(char *buf, uint64_t len) override {
        if (len == 0) co_return 0;
        auto &s = *state.operator->();
        s.lock.lock();
        while (s.reading) {
            if (co_await s.readers.wait(s.lock)) {
                s.lock.unlock();
                co_return Syscall::EINTR;
            }
        }
        s.reading = true;
        s.lock.unlock();
        struct Reader {
            State &s;
            ~Reader() {
                LockGuard g{s.lock};
                s.reading = false;
                s.readers.trigger();
            }
        } reader{s};
        char bounce[FRAME_SIZE];
        uint64_t available = 0;
        {
            LockGuard g{s.lock};
            while (s.head == nullptr && s.writer) {
                if (is_nonblocking()) co_return Syscall::EAGAIN;
                if (co_await s.readable.wait(s.lock)) co_return Syscall::EINTR;
                if (current_thread_dead()) co_return 0;
            }
            for (auto *p = s.head; p && available < std::min<uint64_t>(len, FRAME_SIZE); p = p->next) {
                uint64_t n = std::min<uint64_t>(std::min<uint64_t>(len, FRAME_SIZE) - available,
                                                p->writeOffset - p->readOffset);
                memcpy(bounce + available, (char*)VA{p->page}.va() + p->readOffset, n);
                available += n;
            }
        }
        if (current_thread_dead()) co_return 0;
        uint64_t left = VMM::copy_user_(buf, bounce, available);
        len = available - left;
        uint64_t read = 0;
        LockGuard g{s.lock};
        while (len > 0 && s.head) {
            auto *pipe = s.head;
            uint64_t to_read = std::min(len, pipe->writeOffset-pipe->readOffset);
            read += to_read;
            len -= to_read;
            pipe->readOffset += to_read;

            // we've read all the data; may as well clean up, even if it didn't use the whole page
            if (pipe->readOffset == pipe->writeOffset) {
                physMem.free(pipe->page);
                s.head = pipe->next;
                delete pipe;
                --s.pages;
                if (s.head == nullptr) s.tail = nullptr;
                s.writable.trigger();
            }
        }
        notify_read_and_write_ends(s);

        co_return read ? int64_t(read) : left ? Syscall::EFAULT : 0;
    }

    sync<int64_t> write(const char *buf, uint64_t len) override {
        auto &s = *state.operator->();
        uint64_t written = 0;
        while (len > 0) {
            uint64_t writing = std::min(len, PIPE_BUF);
            LockGuard g{s.lock};
            // Reserve enough room before copying any of this atomic chunk.
            while (s.reader && !s.has_room(writing)) {
                if (is_nonblocking()) co_return written ? int64_t(written) : Syscall::EAGAIN;
                if (co_await s.writable.wait(s.lock)) co_return written ? int64_t(written) : Syscall::EINTR;
                if (current_thread_dead()) co_return written;
            }
            if (!s.reader) co_return written == 0 ? Syscall::EPIPE : int64_t(written);

            while (writing > 0) {
                if (s.tail == nullptr || s.tail->writeOffset == FRAME_SIZE) {
                    auto *page = new PipePage{nullptr, physMem.alloc()};
                    if (s.tail) s.tail->next = page;
                    else s.head = page;
                    s.tail = page;
                    ++s.pages;
                }
                auto *pipe = s.tail;
                uint16_t to_write = std::min(writing, FRAME_SIZE - pipe->writeOffset);

                memcpy(VA{VA{pipe->page}.va() + pipe->writeOffset}, buf, to_write);
                pipe->writeOffset += to_write;
                buf += to_write;

                written += to_write;
                writing -= to_write;
                len -= to_write;
            }
            s.readable.trigger();
            notify_read_and_write_ends(s);
        }

        co_return written;
    }

    sync<int64_t> ioctl(uint64_t cmd, uint64_t arg) override {
        if (cmd != Syscall::FIONREAD) co_return Syscall::ENOTTY;
        int count;
        {
            LockGuard g{state->lock};
            count = int(std::min<uint64_t>(state->buffered(), INT32_MAX));
        }
        co_return Syscall::copy_to_user((void*)arg, &count, sizeof(count)) ? 0 : Syscall::EFAULT;
    }
};

struct FileDescriptor {
    StrongRef<OpenFile> file;
    bool close_on_exec = false;

    FileDescriptor() = default;
    FileDescriptor(StrongRef<OpenFile> f, bool cloexec) : file(f), close_on_exec(cloexec) { acquire(); }
    FileDescriptor(const FileDescriptor &o) : file(o.file), close_on_exec(o.close_on_exec) { acquire(); }
    FileDescriptor &operator=(const FileDescriptor &o) {
        StrongRef<OpenFile> old = file;
        file = o.file;
        close_on_exec = o.close_on_exec;
        acquire();
        release(old);
        return *this;
    }
    ~FileDescriptor() { release(file); }

    // Last descriptor returns file for cleanup
    StrongRef<OpenFile> release_last() {
        StrongRef<OpenFile> f = file;
        file = nullptr;
        if (f == nullptr || f->fd_refs.sub_fetch(1) != 0) return {};
        return f;
    }

private:
    void acquire() { if (file != nullptr) file->fd_refs.add_fetch(1); }
    static void release(StrongRef<OpenFile> f) {
        if (f != nullptr && f->fd_refs.sub_fetch(1) == 0) spawn_close_cleanup(f);
    }
};

struct FileDescriptorTable {
    static constexpr uint64_t MAX_FDS = 1024;
    SpinLock lock;

    uint64_t next_fd;
    uint64_t capacity = 8;
    uint64_t soft_limit = MAX_FDS, hard_limit = MAX_FDS;
    FileDescriptor *table;
    uint64_t *free_fds;

    [[nodiscard]] uint64_t chunks() const { return (capacity + 64 + 1) / 64; }

    void exec_triggered() {
        LockGuard g{lock};
        for (uint64_t i = 0; i < capacity; i++) {
            if (!is_free(i) && table[i].close_on_exec) do_close(i);
        }
        find_next();
    }

    FileDescriptorTable() {
        next_fd = 0;
        table = new FileDescriptor[capacity];
        free_fds = new uint64_t[chunks()];
        memset(free_fds, 0xFF, chunks() * sizeof(uint64_t));
    }

    ~FileDescriptorTable() {
        delete[] table;
        delete[] free_fds;
    }

    void resize(uint64_t newCapacity = 0) {
        auto old_capacity = capacity;
        auto old_chunks = chunks();
        auto *old_table = table;
        auto *old_free_fds = free_fds;

        if (newCapacity == 0) capacity *= 2;
        else capacity = 1ull << (64 - __builtin_clzll(newCapacity - 1));

        table = new FileDescriptor[capacity];
        free_fds = new uint64_t[chunks()];
        memset(free_fds, 0xFF, chunks() * sizeof(uint64_t));

        for (uint64_t fd = 0; fd < old_capacity; fd++) table[fd] = old_table[fd];
        memcpy(free_fds, old_free_fds, old_chunks * sizeof(uint64_t));

        delete[] old_table;
        delete[] old_free_fds;
    }

    bool is_free(uint64_t fd) const { return free_fds[fd/64] & (1ull << (fd % 64)); }

    void destroy() {
        LockGuard g{lock};
        for (uint64_t i = 0; i < capacity; i++) {
            if (!is_free(i)) do_close(i);
        }
        find_next();
    }

    void find_next() {
        next_fd = capacity;
        for (uint64_t fd = 0; fd < capacity; fd++) {
            if (is_free(fd)) { next_fd = fd; return; }
        }
    }

    uint64_t install(StrongRef<OpenFile> file, bool cloexec) {
        if (next_fd >= soft_limit) return Syscall::EMFILE;
        if (next_fd == capacity) resize();
        uint64_t fd = next_fd;
        file->self = WeakRef{file};
        table[fd] = FileDescriptor{file, cloexec};
        free_fds[fd/64] &= ~(1ull << (fd % 64));
        find_next();

        return fd;
    }

    uint64_t open(StrongRef<OpenFile> file, bool cloexec) {
        LockGuard g{lock};
        return install(file, cloexec);
    }

    int64_t open_pair(StrongRef<OpenFile> read, StrongRef<OpenFile> write, bool cloexec, uint32_t *fds) {
        LockGuard g{lock};
        uint64_t available = soft_limit > capacity ? soft_limit - capacity : 0;
        for (uint64_t fd = 0; fd < std::min(capacity, soft_limit) && available < 2; ++fd)
            available += is_free(fd) != 0;
        if (available < 2) return Syscall::EMFILE;
        fds[0] = install(read, cloexec);
        fds[1] = install(write, cloexec);
        return 0;
    }

    uint64_t dup(uint64_t oldFd, uint64_t newFd, bool cloexec) {
        LockGuard g{lock};
        if (oldFd >= capacity) return Syscall::EBADF;
        if (is_free(oldFd)) return Syscall::EBADF;
        if (newFd >= soft_limit) return Syscall::EBADF;

        if (newFd >= capacity) resize(newFd+1);

        // Assignment acquires the new file before releasing the displaced one
        table[newFd] = FileDescriptor{table[oldFd].file, cloexec};
        free_fds[newFd/64] &= ~(1ull << (newFd % 64));

        if (newFd == next_fd) find_next();

        return newFd;
    }

    int64_t dup_min(uint64_t oldFd, uint64_t min, bool cloexec) {
        LockGuard g{lock};
        if (oldFd >= capacity || is_free(oldFd)) return Syscall::EBADF;
        if (min >= soft_limit) return Syscall::EINVAL;

        uint64_t fd = min;
        while (fd < capacity && !is_free(fd)) fd++;
        if (fd >= soft_limit) return Syscall::EMFILE;
        if (fd >= capacity) resize(fd + 1);

        table[fd] = FileDescriptor{table[oldFd].file, cloexec};
        free_fds[fd/64] &= ~(1ull << (fd % 64));
        if (fd == next_fd) find_next();

        return fd;
    }

    int64_t get_cloexec(uint64_t fd) {
        LockGuard g{lock};
        if (fd >= capacity || is_free(fd)) return Syscall::EBADF;
        return table[fd].close_on_exec ? Syscall::FD_CLOEXEC : 0;
    }

    int64_t set_cloexec(uint64_t fd, bool cloexec) {
        LockGuard g{lock};
        if (fd >= capacity || is_free(fd)) return Syscall::EBADF;
        table[fd].close_on_exec = cloexec;
        return 0;
    }

    // Copy ownership under the table lock; the caller may safely suspend.
    StrongRef<OpenFile> get(uint64_t fd) {
        LockGuard g{lock};
        if (fd >= capacity || is_free(fd)) return {};
        return table[fd].file;
    }

    void do_close(uint64_t fd) {
        ASSERT(!is_free(fd));

        table[fd] = FileDescriptor{}; // Cleanup runs asynchronously

        free_fds[fd/64] |= 1ull << (fd % 64);
    }

    // Last descriptor waits for cleanup
    sync<bool> close(uint64_t fd) {
        StrongRef<OpenFile> last;
        {
            LockGuard g{lock};
            if (fd >= capacity || is_free(fd)) co_return false;
            last = table[fd].release_last();
            free_fds[fd/64] |= 1ull << (fd % 64);
            find_next();
        }
        if (last != nullptr) co_await last->close_cleanup();
        co_return true;
    }

    void copy_from(FileDescriptorTable &parent) {
        LockGuard g{parent.lock};

        delete[] table;
        delete[] free_fds;

        capacity = parent.capacity;
        soft_limit = parent.soft_limit;
        hard_limit = parent.hard_limit;
        table = new FileDescriptor[capacity];
        free_fds = new uint64_t[chunks()];
        memset(free_fds, 0xFF, chunks() * sizeof(uint64_t));

        for (uint64_t fd = 0; fd < parent.capacity; fd++) {
            if (parent.is_free(fd)) continue;

            table[fd] = parent.table[fd];
            free_fds[fd/64] &= ~(1ull << (fd % 64));
        }
        find_next();

        next_fd = parent.next_fd;
    }
};

class AudioOpenController {
    struct Gate {
        SpinLock lock;
        bool busy = false;
    };

    StrongRef<Gate> gate_{new Gate};

public:
    AudioOpenController() = default;

    AudioOpenController(const AudioOpenController &) = delete;
    AudioOpenController &operator=(const AudioOpenController &) = delete;

    static bool matches_path(const char *path) {
        constexpr char device_path[] = "/dev/audio0";

        for (uint64_t i = 0; i < sizeof(device_path); ++i) {
            if (path[i] != device_path[i])
                return false;
        }

        return true;
    }
    int64_t open_with_flags(FileDescriptorTable &table, uint64_t flags,
                                                    StrongRef<AC97Driver> hardware = {}) {
        if (flags & Syscall::O_DIRECTORY)
            return Syscall::ENOTDIR;

        const uint64_t access_mode = flags & 0b11;

        if (access_mode != Syscall::O_WRONLY)
            return Syscall::EINVAL;

        constexpr uint64_t allowed_flags =
                Syscall::O_WRONLY | Syscall::O_CLOEXEC | Syscall::O_NOFOLLOW;

        if (flags & ~allowed_flags)
            return Syscall::EINVAL;

        return open(table, (flags & Syscall::O_CLOEXEC) != 0, hardware);
    }

    int64_t open(FileDescriptorTable &table, bool cloexec,
                              StrongRef<AC97Driver> hardware = {}) {
        auto gate = gate_;

        {
            LockGuard g{gate->lock};
            if (gate->busy)
                return Syscall::EBUSY;

            gate->busy = true;
        }

        StrongRef<OpenFile> file{new AudioFile(
                StrongRef<PlaybackState>{new PlaybackState}, hardware)};

        file.free_hook([gate] {
            LockGuard g{gate->lock};
            ASSERT(gate->busy);
            gate->busy = false;
        });

        return static_cast<int64_t>(table.open(file, cloexec));
    }
};

// Stack-abandoning calls must not strand StrongRefs
struct PCB {
    StrongRef<AddressSpace> const as{};
    WeakRef<PCB> self;
    uint64_t const pid;
    uint64_t ppid = 0;
    FileDescriptorTable fd_table;
    SpinLock limit_lock;
    uint64_t stack_soft = 8 * 1024 * 1024, stack_hard = 64 * 1024 * 1024;
    uint64_t main_stack_base = 0, main_stack_top = 0;
    uint32_t dumpable = 1;
    static StrongRef<TCB> find_thread(uint64_t tid);
    static StrongRef<PCB> find_process(uint64_t pid);
    static uint64_t process_count();

    // signal action struct
    // handler: the function to call when the signal is delivered
    // flags: the flags for the signal
    // restorer: where the handler returns to; it calls rt_sigreturn
    // mask: signals also blocked while the handler runs
    struct SignalAction { 
        uint64_t handler = 0;
        uint64_t flags = 0;
        uint64_t restorer = 0;
        uint64_t mask = 0;
    };

    // number of signals
    static constexpr int NSIG = 65;

    // SIG_DFL: default signal handler
    // SIG_IGN: ignore signal
    // SIGKILL: kill process
    // SIGSTOP: stop process
    static constexpr uint64_t SIG_DFL = 0;
    static constexpr uint64_t SIG_IGN = 1;
    static constexpr uint64_t SIGKILL = 9;
    static constexpr uint64_t SIGSTOP = 19;

    // get the bit for a signal
    static constexpr uint64_t sig_bit(uint64_t sig) { return 1ull << (sig - 1); }

    // check if a signal is valid
    static constexpr bool valid_signal(uint64_t sig) { return sig >= 1 && sig < NSIG; }

    // blockable signals
    // (plain shifts: sig_bit can't be called here, the class isn't complete yet)
    static constexpr uint64_t BLOCKABLE = ~((1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1)));

    // default ignored signals: SIGCHLD, SIGURG, SIGWINCH, and, with no job
    // control, SIGCONT and the stop signals
    static constexpr uint64_t DEFAULT_IGNORED = (1ull << (17 - 1)) | (1ull << (18 - 1)) | (1ull << (19 - 1)) | (1ull << (20 - 1)) |
                                                (1ull << (21 - 1)) | (1ull << (22 - 1)) | (1ull << (23 - 1)) | (1ull << (28 - 1));
    
    // caller holds signal_lock
    bool ignores(uint64_t sig) const {
        uint64_t handler = actions[sig].handler;
        return handler == SIG_IGN || (handler == SIG_DFL && (DEFAULT_IGNORED & sig_bit(sig)));
    }


    // siginfo's si_code for signals that aren't faults
    static constexpr int32_t SI_USER = 0;      // kill
    static constexpr int32_t SI_KERNEL = 0x80; // the kernel (alarm)
    static constexpr int32_t SI_TKILL = -6;    // tgkill, tkill

    // who sent a pending signal, for its siginfo
    struct SigSource {
        uint32_t pid=0;
        int32_t code = SI_USER;
    };

    // the kernel's first real-time signal (glibc keeps 32 and 33 for itself)
    static constexpr uint64_t SIGRTMIN = 32;

    // sigaltstacss ss_flags
    static constexpr uint32_t SS_ONSTACK = 1, SS_DISABLE = 2;

    // extra instances of real time signals already pending, oldest first
    // when it's full more are dropped (linux RLIMIT_SIGPENDING)
    struct SigQueue {
        static constexpr uint32_t MAX = 32;

        struct Entry {
            uint32_t sig;
            SigSource source;
        };

        Entry entries[MAX];

        uint32_t count=0;

        // removes the oldest instance of sig into source; false if none
        bool take(uint64_t sig, SigSource &source) {
            for (uint32_t i = 0; i < count; ++i) {
                if (entries[i].sig != sig) continue;
                // set the source and keep the queue
                source = entries[i].source;
                for (; i+1 < count; ++i) entries[i] = entries[i + 1];
                --count;
                return true;
            }
            return false;
        }

        // drops every instance of the signals in bits
        void discard(uint64_t bits) {
            uint32_t kept = 0;
            // discard the signal from the queue
            for (uint32_t i=0; i < count; ++i)
                if (!(bits & sig_bit(entries[i].sig))) entries[kept++] = entries[i];
            count = kept;
        }
    };

    // adds sig to a pending set
    // standard signals dont queue, real-time ones do
    // caller holds signal_lock
    static void queue_signal(uint64_t &pending_set, SigSource *sources, SigQueue &queue, uint64_t sig, SigSource source) {
        // if the signal is not pending
        // add it to the pending set and set the source
        if (!(pending_set & sig_bit(sig))) {
            sources[sig] = source;
            pending_set |= sig_bit(sig);
            // if signal is real time signal and queue not full
        } else if (sig >= SIGRTMIN && queue.count < SigQueue::MAX) {
            queue.entries[queue.count++] = {uint32_t(sig), source};
        }
    }

    // signal_lock guards actions, the process pending set, sources and queue
    // and every threads thread_pending, thread_source and thread_rt_queue
    SpinLock signal_lock;
    SignalAction actions[NSIG];
    SigSource signal_source[NSIG]{};
    SigQueue signal_rt_queue;
    uint64_t pending = 0, alarm_deadline = 0;
    uint32_t death_signal = 0;
    bool finished = false;
    static int64_t send_signal(int64_t pid, uint32_t sig, uint32_t sender);
    // tgkill: sig to thread tid of process tgid only. 0, or ESRCH if there's
    // no such live thread.
    static int64_t send_thread_signal(int64_t tgid, int64_t tid, uint32_t sig, uint32_t sender);
    void terminate(uint32_t sig);

private:
    SpinLock cwd_lock;
    vfs::Location cwd;
public:
    vfs::Location get_cwd() {
        LockGuard g{cwd_lock};
        return cwd;
    }
    void set_cwd(vfs::Location dir) {
        LockGuard g{cwd_lock};
        cwd = dir;
    }
    private:
        StrongRef<Node> exe{};
    public:
        StrongRef<Node> get_exe() {
            LockGuard g{cwd_lock};
            return exe;
        }
        void set_exe(StrongRef<Node> file) {
            LockGuard g{cwd_lock};
            exe = file;
        }

    // owned by the parent until wait_child reaps it
    StrongRef<PCB> children{};
    StrongRef<PCB> sibling{};

private:
    static ChainingHashMap<WeakRef<PCB>> process_table;
    static uint64_t current_pid;
    static bool has_rolled_over;
    static SpinLock pid_lock;

    static uint64_t provision_pid();

    explicit PCB(uint64_t pid)
        : as(AddressSpace::create()), pid(pid) {}

public:
    Mutex<uint32_t> alive_threads;
    // Non-owning. Lifetime: each TCB's anchor until free_mm clears it.
    TCB *leader = nullptr;
    TCB *tail = nullptr;

    Future<uint64_t> exit_code;

    static sync<StrongRef<TCB>> create(StrongRef<Node> init, uint64_t stack_size);

private:
    SpinLock forkLock;
public:
    sync<StrongRef<PCB>> fork(const UserContext &ctx);
    sync<uint64_t> exec(TCB *t, StrongRef<Node> file, const char *path, char **argv, char **envp);
    sync<uint64_t> wait_child(uint64_t pid, bool &found);
    sync<StrongRef<TCB>> create_thread();
    void finish(uint64_t exit_code);

    PCB(const PCB &) = delete;
    PCB &operator=(const PCB &) = delete;

    ~PCB() = default;
};

struct DrainDeadMm;
struct MmKillNode
{
    MmKillNode *next;

    uint64_t kill_target_cr3;
    DrainDeadMm *kill_drain_request;
};
inline SpinLock kill_list_lock{};
inline MmKillNode *kill_list = nullptr;

void drop_to_kernel_cr3();

constexpr uint64_t USER_FLAGS = 0xCD5;
constexpr uint64_t FORCED_FLAGS = 0x202;
constexpr uint64_t PROCESS_STACK_SIZE = 8 * 1024 * 1024;
constexpr uint64_t MAX_STACK_SIZE = 64 * 1024 * 1024;

void free_strings(char **v);
sync<int64_t> sleep_until(uint64_t deadline);
void poll_sleepers();

// a CPU fault delivered as a signal
struct FaultInfo {
    int sig = 0;          // 0: not a fault
    int code = 0;         // si_code
    uintptr_t addr = 0;   // si_addr and CR2
    uint64_t trapno = 0;  // the exception vector
    uint64_t err = 0;     // the exception error code
};

// fire only queues work, without locks.
// Reinsert afterward, rechecking lazy deadlines.
struct TimerNode {
    uint64_t deadline = 0;
    TimerNode *next = nullptr;
    bool queued = false;
    virtual void fire() = 0;
protected:
    ~TimerNode() = default;
};
void timer_insert(TimerNode *n, uint64_t deadline);
bool timer_move(TimerNode *n, uint64_t deadline); // False if not queued
bool timer_remove(TimerNode *n); // Retain node if already firing
void poll_timers(); // Fire expired TimerNodes

struct TCB {
    static SpinLock tid_lock;
    static uint64_t current_tid;
    static uint64_t provision_tid();

    // Must stay first — syscallHandler_ / offsetof.
    UserContext context{};

    Future<uint64_t> exit_code;

    const uint64_t tid;
    StrongRef<PCB> const process{};

    WeakRef<TCB> self{};
    // Process-list pin (keeps TCB alive in user / between queue ops).
    StrongRef<TCB> anchor{};
    // thread_queue pin.
    StrongRef<TCB> queue_pin{};

    TCB *next_process = nullptr;
    TCB *next_ready = nullptr;

    bool zombie = false;
    bool preempted = false;   // set by the timer; picks the thread's queue on its next add
    uint64_t ready_at = 0;    // TSC when it was last queued
    uint64_t clear_tid_addr = 0;
    sync<void> clear_tid();
    uint64_t blocked_signals = 0, signal_frame = 0;
    
    // signals sent to this thread only (tgkill) 
    // process->signal_lock guards both
    uint64_t thread_pending = 0;
    PCB::SigSource thread_source[PCB::NSIG]{};
    PCB::SigQueue thread_rt_queue;

    // removes next unblocked
    // not ignored signal from thread_pending
    // from process->pending; 0 if none
    // caller holds process->signal_lock
    int take_pending(PCB::SigSource &source);

    // sigaltstack's stack; flags: SS_DISABLE, or 0 when there is one
    // only this thread changes it
    struct { uint64_t sp = 0, size = 0; uint32_t flags = 2;} altstack;

    // ss_flags for user stack pointer sp: SS_DISABLE, SS_ONSTACK or 0
    uint32_t altstack_flags(uint64_t sp) const {
        if (altstack.size == 0) return PCB::SS_DISABLE;
        return sp > altstack.sp && sp - altstack.sp <= altstack.size ? PCB::SS_ONSTACK : 0;
    }

    struct FutexRestart {
        uint64_t deadline = UINT64_MAX, instruction = 0;
        uint64_t address = 0, operation = 0, value = 0, timeout = 0, bits = 0;
        bool active = false;
    } futex_restart;
    uint64_t syscall_deadline = UINT64_MAX;
    uint64_t syscall_number = 0;
    bool syscall_restartable = false;
    uint32_t no_new_privs = 0;
    char name[16] = "init";
    void interrupt_wait();
    uint64_t saved_wait_mask = 0;
    bool restore_wait_mask = false;
    bool signal_pending();
    bool deliver_signal(const FaultInfo &fault = {});

    bool restore_signal();

    // Never unmap caller-owned clone3 stacks
    uint64_t stack_base = 0, stack_size = 0, guard_size = 0;

    TCB(StrongRef<PCB> process, uint64_t tid)
        : tid(tid), process(process) {
        context.rflags = FORCED_FLAGS;
    }

    sync<bool> setup_stack(uint64_t stack_size, int prot = VMM::PROT_READ | VMM::PROT_WRITE) {
        CCB::current()->current_thread = this;

        bool main = process->leader == nullptr || process->leader == this;
        if (main) stack_size = MAX_STACK_SIZE;
        this->stack_size = stack_size;
        this->guard_size = FRAME_SIZE;

        // aslr: slide stack down rand num of pages (>=256mb)
        uint64_t slide = 0;
        slide = ELF::randomSlide(0x10000);
        void *hint = (void*)(0x700000000000ull - tid * (MAX_STACK_SIZE + FRAME_SIZE) - slide);

        // reserve guard + stack as PROT_NONE, then open up everything above the guard page
        auto reservation = (uintptr_t)co_await VMM::mmap(
            hint, guard_size + stack_size, VMM::PROT_NONE,
            VMM::MAP_PRIVATE | VMM::MAP_ANONYMOUS, {}, 0);
        if ((void *)reservation == VMM::MAP_FAILED) co_return false;

        stack_base = reservation + guard_size;
        void *mapped = co_await VMM::mmap((void*)stack_base, stack_size, prot,
            VMM::MAP_PRIVATE | VMM::MAP_ANONYMOUS | VMM::MAP_FIXED | (main ? VMM::MAP_KERNEL_STACK : 0), {}, 0);
        if (mapped != (void*)stack_base) {
            co_await VMM::munmap((void*)reservation, guard_size + stack_size);
            co_return false;
        }
        uintptr_t stack_top = (stack_base + stack_size) & ~uintptr_t(15);
        if (main) {
            LockGuard g{process->limit_lock};
            process->main_stack_base = stack_base;
            process->main_stack_top = stack_top;
        }
        context.rsp = stack_top;
        co_return true;
    }

    TCB(StrongRef<PCB> process, const UserContext &parent_ctx, uint64_t tid)
        : context(parent_ctx), tid(tid), process(process) {}

    [[noreturn]] void resume();
};
} // namespace impl
