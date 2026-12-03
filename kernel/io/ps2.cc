#include "ps2.h"

#include "machine/machine.h"
#include "lib/print.h"
#include <cstdint>
#include "async/async.h"
#include "ps2_keymap.h"
#include "async/event.h"
#include "structures/pcb.h"
#include "syscall.h"
#include "structures/ccb.h"
#include "structures/idt.h"
#include "machine/x86_64.h"
#include "memory/vmm.h"
#include "machine/ioapic.h"

extern "C" void ps2Handler_();
namespace {

constexpr uint16_t DATA = 0x60;
constexpr uint16_t STATUS = 0x64;
constexpr uint16_t COMMAND = 0x64;
constexpr uint64_t MAX_TRIES = 1000000;
constexpr uint64_t INPUT_CAPACITY = 256;

input_event input_ring[INPUT_CAPACITY]{};
uint64_t input_head = 0;
uint64_t input_count = 0;
uint64_t input_dropped = 0;

SpinLock input_lock;
impl::SignalEvent input_available;

struct Listener {
    PollQueue *queue;
    Listener *next;
};
Listener *listeners = nullptr; // input_lock

bool wait_then_write() {
    for (uint64_t i = 0; i < MAX_TRIES; i++) {
        if (!(inb(STATUS) & 0x02)) return true;
    }
    KPRINT("ps2 timed out waiting to write\n");
    return false;
}

bool wait_then_read() {
    for (uint64_t i = 0; i < MAX_TRIES; i++) {
        if (inb(STATUS) & 0x01) return true;
    }
    KPRINT("ps2 timed out waiting to read\n");
    return false;
}

// send command to the controller
void send_cmd(uint8_t cmd) {
    wait_then_write();
    outb(COMMAND, cmd);
}

// send data to the keyboard
void send_data(uint8_t byte) {
    wait_then_write();
    outb(DATA, byte);
}

// read data from the keyboard
uint8_t read_data() {
    wait_then_read();
    return inb(DATA);
}

uint8_t mouse_packet_size = 0;
bool read_mouse_reply(uint8_t &reply){
    for(uint64_t i = 0; i < MAX_TRIES; i++){
        uint8_t status = inb(STATUS);
        if(!(status & 0x01)) continue;

        uint8_t data = inb(DATA);

        if((status & 0xC0) || !(status & 0x20)) return false;

        reply = data;
        return true;
    }

    return false;
}

bool mouse_command(uint8_t byte){
    if(!wait_then_write()) return false;
    outb(COMMAND, 0xD4);

    if(!wait_then_write()) return false;
    outb(DATA, byte);

    uint8_t reply = 0;
    return read_mouse_reply(reply) && reply == 0xFA;
}

bool set_mouse_rate(uint8_t rate){
    return mouse_command(0xF3) && mouse_command(rate);
}

constexpr uint8_t INPUT_VECTOR = IOAPIC::PS2_VECTOR;
constexpr uint64_t RAW_CAPACITY = 1024;

struct RawByte {
    uint8_t status;
    uint8_t data;
};

RawByte raw_ring[RAW_CAPACITY]{};
uint64_t raw_head = 0;
uint64_t raw_count = 0;
uint64_t raw_dropped = 0;

SpinLock raw_lock;
// Kernel decoder worker, not a user syscall: signals must not abandon input.
::Event raw_available;

bool input_started = false;

void route_input_irq(uint32_t irq, uint32_t destination, bool masked){
    IOAPIC::routeIsa(irq, INPUT_VECTOR, destination, masked);
}

void capture_bytes(){
    while(true){
        uint8_t status = inb(STATUS);
        if(!(status & 0x01)) break;

        uint8_t data = inb(DATA);
        if(raw_count == RAW_CAPACITY){
            raw_dropped++;
            continue;
        }

        uint64_t tail = (raw_head+raw_count)%RAW_CAPACITY;
        raw_ring[tail] = RawByte{status, data};
        raw_count++;
    }

    if(raw_count != 0) raw_available.trigger();
}


} // namespace

void PS2::init() {
  send_cmd(0xAD);
  send_cmd(0xA7); // turn off keyboard and mouse

  while (inb(STATUS) & 0x01) { // clear port
    inb(DATA);
  }

  send_cmd(0x20);
  uint8_t config = read_data();

  config &= ~(0x01 | 0x02); // interrupts off
  config &= ~0x20; // mouse clock enabled.
  config |= 0x10;  // keep keyboard disabled during mouse setup.
  config |= 0x40; // translation on

  send_cmd(0x60);
  send_data(config);

  send_cmd(0xA8); // turn on mouse
  uint8_t id = 0;
  bool ok =
      mouse_command(0xF6) && // Defaults; reporting disabled.
      set_mouse_rate(200) &&
      set_mouse_rate(100) &&
      set_mouse_rate(80) &&
      mouse_command(0xF2) && // Request device ID.
      read_mouse_reply(id);

  // Accept ordinary mice and the wheel mode we understand.
  if(ok && (id == 0 || id == 3) && mouse_command(0xF4)){
      mouse_packet_size = (id == 3) ? 4 : 3;
      KPRINT("ps2: mouse id ? packet size ?\n", id, Dec(mouse_packet_size));
  } else{
      KPRINT("ps2: mouse setup failed\n");
  }

  send_cmd(0xAE); // Enable keyboard.
}

void PS2::decode_keyboard(uint8_t byte) {
    // TODO: lock e0_detected if we have multiple cores
    static bool e0_detected = false;
    bool key_released = (byte & 0x80);
    uint8_t key_code = (byte & 0x7F);

    if (byte == 0xE0) e0_detected = true;
    else {
        uint16_t decoded_key = 0;
        if (e0_detected) {
            decoded_key = PS2::E0_TO_SDL[key_code];
            e0_detected = false;
        } else decoded_key = PS2::SET1_TO_SDL[key_code];

        if (decoded_key == 0) KPRINT("ps2: unknown key byte ?\n", byte);
        else handle_event(Event{Type::KEYBOARD, decoded_key, key_released ? 0 : 1});
    }
}

void PS2::decode_mouse(uint8_t byte) {
    // check if mouse is disabled
    if(mouse_packet_size == 0) return;
    // TODO: lock these if we have multiple cores
    static uint8_t packet_no = 0;
    static uint8_t packet[4];
    static uint8_t prev_buttons = 0;

    // out of sync check
    if (packet_no == 0 && !(byte & 0x08)) {
        KPRINT("ps2: mouse resync, dropped byte ?\n", byte);
        return;
    }

    packet[packet_no] = byte;
    packet_no++;
    if (packet_no < mouse_packet_size) return;
    packet_no = 0;


    uint8_t flags = packet[0];

    // movement
    int16_t dx = packet[1];
    int16_t dy = packet[2];
    if (flags & 0x10) dx -= 256;
    if (flags & 0x20) dy -= 256;
    if (flags & 0xC0) dx = dy = 0; // overflow

    // dy > 0 = mouse moved up, need to resolve w graphics
    // if we should invert for them

    if (dx != 0) handle_event(Event{Type::MOTION, 0, dx});
    if (dy != 0) handle_event(Event{Type::MOTION, 1, dy});

    // buttons
    uint8_t buttons = flags & 0x07;
    uint8_t changed = buttons ^ prev_buttons;
    for (uint16_t i = 0; i < 3; i++) {
        if (changed & (1 << i)) handle_event(Event{Type::BUTTON, i, (buttons & (1 << i)) ? 1 : 0});
    }
    prev_buttons = buttons;

    if(mouse_packet_size == 4){
        int16_t wheel = packet[3];

        // sign extend the full fourth byte for mouse ID 3.
        if(wheel & 0x80) wheel -= 256;
        if(wheel != 0) handle_event(Event{Type::SCROLL, 0, -wheel});
    }
}

async<void> PS2::process_input(){
    while(true){
        RawByte byte;

        {
            LockGuard guard{raw_lock};

            while(raw_count == 0) co_await raw_available.wait(raw_lock);

            byte = raw_ring[raw_head];
            raw_head = (raw_head + 1) % RAW_CAPACITY;
            raw_count--;
        }

        // discard bytes marked with timeout/parity errors.
        if(byte.status & 0xC0) continue;

        if(byte.status & 0x20){
            decode_mouse(byte.data);
        } else {
            decode_keyboard(byte.data);
        }
    }
}

void PS2::start_interrupts(){
    ASSERT(!input_started);
    input_started = true;

    bool was_disabled = disable();

    uint32_t destination = impl::CCB::current()->apic_id;
    ASSERT(destination < 256);

    IDT::interrupt(INPUT_VECTOR, uintptr_t(ps2Handler_));

    route_input_irq(1, destination, true);
    route_input_irq(12, destination, true);

    auto command = [](uint8_t value){
        ASSERT(wait_then_write());
        outb(COMMAND, value);
    };

    // pause both ports while changing the controller configuration.
    command(0xAD);
    command(0xA7);

    {
        LockGuard guard{raw_lock};
        capture_bytes();
    }

    command(0x20);
    ASSERT(wait_then_read());
    uint8_t config = inb(DATA);

    // clear iqr bits
    config &= ~0x33;
    // enable keyboard irq
    config |= 0x41;
    // enable mouse irq if the mouse is enabled
    if(mouse_packet_size != 0) config |= 0x02;

    process_input();

    command(0x60);
    ASSERT(wait_then_write());
    outb(DATA, config);

    route_input_irq(1, destination, false);
    route_input_irq(12, destination, mouse_packet_size == 0);

    {
        LockGuard guard{raw_lock};
        capture_bytes();
    }

    restore(was_disabled);
}

extern "C" void ps2Handler(){
    {
        LockGuard guard{raw_lock};
        capture_bytes();
    }

    Msr::EOI().write(0);
}

void PS2::handle_event(Event event) {
    LockGuard guard{input_lock};
    if (input_count == INPUT_CAPACITY){
        input_dropped++;
        return;
    }

    uint64_t tail = (input_head+input_count)%INPUT_CAPACITY;

    input_ring[tail] = input_event{(uint16_t)(event.type), event.code, event.value};

    input_count++;
    input_available.trigger();
    for (auto *l = listeners; l; l = l->next) l->queue->notify(Poll::IN | Poll::RDNORM);
}

void PS2::add_listener(PollQueue *queue) {
    auto *l = new Listener{queue, nullptr};
    LockGuard guard{input_lock};
    l->next = listeners;
    listeners = l;
}

void PS2::remove_listener(PollQueue *queue) {
    Listener *found = nullptr;
    {
        LockGuard guard{input_lock};
        for (auto **p = &listeners; *p; p = &(*p)->next) {
            if ((*p)->queue == queue) {
                found = *p;
                *p = found->next;
                break;
            }
        }
    }
    delete found;
}

bool PS2::events_ready() {
    LockGuard guard{input_lock};
    return input_count != 0;
}

uint64_t PS2::dropped_events() {
    LockGuard guard{input_lock};
    return input_dropped;
}

sync<uint64_t> PS2::read_events(char *buf, uint64_t len, bool nonblocking) {
    if(len == 0) co_return 0;

    if(len%sizeof(input_event) != 0){
        co_return Syscall::EINVAL;
    }

    LockGuard guard{input_lock};
    while(input_count == 0){
        if(nonblocking) co_return Syscall::EAGAIN;

        if (co_await input_available.wait(input_lock)) co_return Syscall::EINTR;

        if(impl::current_thread_dead()) co_return 0;
    }

    uint64_t limit = len/sizeof(input_event);
    uint64_t copied = 0;

    while(copied < limit && input_count != 0) {
        memcpy(buf + copied*sizeof(input_event), &input_ring[input_head], sizeof(input_event));

        input_head = (input_head+1)%INPUT_CAPACITY;
        input_count--;
        copied++;
    }

    co_return copied * sizeof(input_event);
}
