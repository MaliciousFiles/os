#pragma once

#include <cstdint>
#include "async/async.h"
#include "async/sync.h"
#include "user/libc/include/input_event.h"

class PollQueue;

namespace PS2 {

bool events_ready();

// open input files' poll queues, notified when an event arrives
void add_listener(PollQueue *queue);
void remove_listener(PollQueue *queue);
uint64_t dropped_events();

sync<uint64_t> read_events(char *buf, uint64_t len, bool nonblocking = false);

enum class Type : uint64_t {
    KEYBOARD = 1, BUTTON = 2, MOTION = 3, SCROLL = 4
};

struct Event {
    Type type;
    uint16_t code; // sdl scancode, button, axis
    int32_t value; // how much mouse movement, pressed, released (also if we add scroll wheel)
};

// sets up ps2 controller
void init();

void decode_keyboard(uint8_t byte);

void decode_mouse(uint8_t byte);

void handle_event(Event event);

void start_interrupts();
async<void> process_input();

} // namespace PS2
