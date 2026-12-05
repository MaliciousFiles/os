#include "config.h"

#include "audio0.h"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "althrd_setname.h"
#include "core/device.h"
#include "core/helpers.h"
#include "gsl/gsl"

#if HAVE_CXXMODULES
import logging;
#else
#include "core/logging.h"
#endif

namespace {

using namespace std::string_view_literals;

constexpr auto DeviceName = "OS /dev/audio0"sv;
constexpr auto DevicePath = "/dev/audio0";
constexpr auto StopRequest = 0x00004102UL;
constexpr auto SampleRate = 48000u;
constexpr auto PeriodFrames = 1024u;
constexpr auto BufferFrames = PeriodFrames * 4u;

class FileHandle {
    int mFd{-1};

public:
    FileHandle() = default;
    FileHandle(const FileHandle&) = delete;
    FileHandle(FileHandle&& rhs) noexcept : mFd{std::exchange(rhs.mFd, -1)} { }
    ~FileHandle() { close(); }

    auto operator=(const FileHandle&) -> FileHandle& = delete;
    auto operator=(FileHandle&& rhs) noexcept -> FileHandle&
    {
        close();
        mFd = std::exchange(rhs.mFd, -1);
        return *this;
    }

    auto open() -> bool
    {
        close();
        mFd = ::open(DevicePath, O_WRONLY | O_CLOEXEC);
        return mFd != -1;
    }

    void close()
    {
        if(mFd != -1)
            ::close(mFd);
        mFd = -1;
    }

    [[nodiscard]] auto write(std::span<const std::byte> bytes) const -> ssize_t
    { return ::write(mFd, bytes.data(), bytes.size()); }

    [[nodiscard]] auto stop() const -> int
    { return ::ioctl(mFd, StopRequest, static_cast<void*>(nullptr)); }

    [[nodiscard]] auto get() const noexcept -> int { return mFd; }
};

struct Audio0Playback final : BackendBase {
    explicit Audio0Playback(gsl::not_null<DeviceBase*> device) noexcept : BackendBase{device} { }
    ~Audio0Playback() override { stop(); }

    void mixerProc();
    void open(std::string_view name) override;
    auto reset() -> bool override;
    void start() override;
    void stop() override;

    FileHandle mFd;
    std::vector<std::byte> mMixData;
    std::atomic<bool> mKillNow{true};
    std::thread mThread;
};

void Audio0Playback::mixerProc()
{
    SetRTPriority();
    althrd_setname(GetMixerThreadName());

    const auto frameStep = std::size_t{mDevice->channelsFromFmt()};
    const auto frameSize = std::size_t{mDevice->frameSizeFromFmt()};

    while(!mKillNow.load(std::memory_order_acquire)
        && mDevice->Connected.load(std::memory_order_acquire))
    {
        auto pending = std::span{mMixData};
        mDevice->renderSamples(pending.data(),
            gsl::narrow_cast<unsigned>(pending.size() / frameSize), frameStep);

        while(!pending.empty() && !mKillNow.load(std::memory_order_acquire))
        {
            const auto written = mFd.write(pending);
            if(written > 0)
            {
                const auto count = static_cast<std::size_t>(written);
                if(count <= pending.size() && count % frameSize == 0)
                {
                    pending = pending.subspan(count);
                    continue;
                }
            }
            if(written < 0 && errno == EINTR)
                continue;
            if(mKillNow.load(std::memory_order_acquire))
                break;

            const auto error = written >= 0 ? std::string{"invalid PCM write count"}
                : std::generic_category().message(errno);
            ERR("audio0 write failed: {}", error);
            mDevice->handleDisconnect("Failed writing /dev/audio0: {}", error);
            return;
        }
    }
}

void Audio0Playback::open(std::string_view name)
{
    if(name.empty())
        name = DeviceName;
    else if(name != DeviceName)
        throw al::backend_exception{al::backend_error::NoDevice,
            "Device name \"{}\" not found", name};

    if(!mFd.open())
        throw al::backend_exception{al::backend_error::NoDevice,
            "Could not open {}: {}", DevicePath, std::generic_category().message(errno)};

    mDeviceName = name;
}

auto Audio0Playback::reset() -> bool
{
    mDevice->FmtType = DevFmtShort;
    mDevice->FmtChans = DevFmtStereo;
    mDevice->mSampleRate = SampleRate;
    mDevice->mUpdateSize = PeriodFrames;
    mDevice->mBufferSize = BufferFrames;

    setDefaultWFXChannelOrder();
    mMixData.resize(std::size_t{PeriodFrames} * mDevice->frameSizeFromFmt());
    return true;
}

void Audio0Playback::start()
{
    if(mFd.get() == -1 && !mFd.open())
        throw al::backend_exception{al::backend_error::NoDevice,
            "Could not reopen {}: {}", DevicePath, std::generic_category().message(errno)};

    try {
        mKillNow.store(false, std::memory_order_release);
        mThread = std::thread{&Audio0Playback::mixerProc, this};
    }
    catch(std::exception& e) {
        mKillNow.store(true, std::memory_order_release);
        mFd.close();
        throw al::backend_exception{al::backend_error::DeviceError,
            "Failed to start mixing thread: {}", e.what()};
    }
}

void Audio0Playback::stop()
{
    const auto wasRunning = !mKillNow.exchange(true, std::memory_order_acq_rel);
    if(wasRunning && mFd.get() != -1)
    {
        int result;
        do { result = mFd.stop(); } while(result < 0 && errno == EINTR);
        if(result < 0)
            WARN("audio0 STOP failed: {}", std::generic_category().message(errno));
    }
    if(mThread.joinable())
        mThread.join();
    mFd.close();
}

}

auto Audio0BackendFactory::init() -> bool
{ return true; }

auto Audio0BackendFactory::querySupport(BackendType type) -> bool
{ return type == BackendType::Playback; }

auto Audio0BackendFactory::enumerate(BackendType type) -> std::vector<std::string>
{
    if(type == BackendType::Playback)
        return {std::string{DeviceName}};
    return {};
}

auto Audio0BackendFactory::createBackend(gsl::not_null<DeviceBase*> device,
    BackendType type) -> BackendPtr
{
    if(type == BackendType::Playback)
        return BackendPtr{new Audio0Playback{device}};
    return nullptr;
}

auto Audio0BackendFactory::getFactory() -> BackendFactory&
{
    static Audio0BackendFactory factory{};
    return factory;
}
