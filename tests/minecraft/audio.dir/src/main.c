#include "../../probe.h"
#include <fcntl.h>
#include <sys/ioctl.h>
#include <errno.h>

int main(void) {
    int fd = open("/dev/audio0", O_WRONLY);
    CHECK("audio_open", fd >= 0);
    if (fd >= 0) {
        struct audio_info {
            uint32_t version, bytes, rate, channels, format, frame_bytes, capacity, reserved_frames;
            uint64_t generation;
            uint32_t state, flags;
            uint64_t reserved[2];
        } info = {0};
        CHECK("audio_format_info", ioctl(fd, 0x80404101, &info) == 0 && info.version == 1 &&
            info.bytes == 64 && info.rate == 48000 && info.channels == 2 && info.format == 1 && info.frame_bytes == 4);
        int16_t frames[2048];
        for (int i = 0; i < 2048; ++i) frames[i] = (i / 48) % 2 ? 4000 : -4000;
        CHECK("audio_pcm_48k_stereo_s16", write(fd, frames, sizeof(frames)) == sizeof(frames));
        int copy = dup3(fd, 60, 0);
        CHECK("audio_dup", copy >= 0);
        CHECK("audio_nonlast_close", close(fd) == 0 && copy >= 0 && write(copy, frames, sizeof(frames)) == sizeof(frames));
        if (copy >= 0) {
            CHECK("audio_stop", ioctl(copy, 0x4102, 0) == 0);
            CHECK("audio_stopped_epipe", write(copy, frames, sizeof(frames)) == -1 && errno == EPIPE);
            CHECK("audio_last_close", close(copy) == 0);
        }
        fd = open("/dev/audio0", O_WRONLY);
        CHECK("audio_restart", fd >= 0 && close(fd) == 0);
    }
    DEFER("audio_openal_shared_library_mixing_streaming_lwjgl_and_captured_waveform");
    return finish();
}
