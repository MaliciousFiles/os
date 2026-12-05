#include "../../probe.h"
#include <fcntl.h>
#include <errno.h>
#include <input_event.h>
#include <poll.h>
#include <sys/epoll.h>

int main(void) {
    int fd = open("/dev/input0", O_RDONLY | O_NONBLOCK);
    CHECK("input_open", fd >= 0);
    if (fd >= 0) {
        struct input_event event;
        CHECK("input_record_abi", sizeof(event) == 8);
        CHECK("input_empty_nonblocking", read(fd, &event, sizeof(event)) == -1 && errno == EAGAIN);
        struct pollfd p = {fd, POLLIN, 0};
        CHECK("input_poll_idle", poll(&p, 1, 0) == 0);
        int ep = epoll_create1(0);
        struct epoll_event watch = {.events = EPOLLIN, .data.fd = fd};
        CHECK("input_epoll_register", ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, fd, &watch) == 0);
        CHECK("input_epoll_idle", ep >= 0 && epoll_wait(ep, &watch, 1, 0) == 0);
        int copy = dup3(fd, 60, 0);
        CHECK("input_shared_flags", copy >= 0 && fcntl(copy, F_SETFL, 0) == 0 && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
        fcntl(fd, F_SETFL, O_NONBLOCK);
        puts("INPUT_READY");
        unsigned observed = 0;
        /* The host injects a press/release, relative X/Y, button and wheel. */
        for (int attempt = 0; attempt < 30 && observed != 127; ++attempt) {
            if (ep < 0 || epoll_wait(ep, &watch, 1, 100) != 1) continue;
            while (read(fd, &event, sizeof(event)) == sizeof(event)) {
                if (event.type == 1 && event.code == 4) observed |= event.value ? 1 : 2;
                if (event.type == 3 && event.code == 0 && event.value) observed |= 4;
                if (event.type == 3 && event.code == 1 && event.value) observed |= 8;
                if (event.type == 2 && event.code == 0) observed |= event.value ? 16 : 32;
                if (event.type == 4 && event.value) observed |= 64;
            }
        }
        CHECK("input_injected_key_press_release", (observed & 3) == 3);
        CHECK("input_injected_relative_xy", (observed & 12) == 12);
        CHECK("input_injected_button_press_release", (observed & 48) == 48);
        CHECK("input_injected_scroll", (observed & 64) == 64);
        /* Let the host complete the final wheel-button release before exit. */
        usleep(200000);
        if (copy >= 0) close(copy);
        if (ep >= 0) close(ep);
        close(fd);
    }
    DEFER("input_modifiers_repeat_overflow_focus_and_grab");
    DEFER("input_lwjgl_native_translation_not_custom_stream_alone");
    return finish();
}
