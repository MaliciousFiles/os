#pragma once

#include <cstdint>
#include "async/mutex.h"
#include "machine/limine.h"

struct FrameBuffer {
  uint64_t address;
  uint64_t width;
  uint64_t height;
  uint64_t pitch;
  uint16_t bpp;
  uint8_t red_mask_size;
  uint8_t red_mask_shift;
  uint8_t green_mask_size;
  uint8_t green_mask_shift;
  uint8_t blue_mask_size;
  uint8_t blue_mask_shift;
  uint8_t unused[7];
  uint64_t edid_size;
  uint64_t mode_count;
  limine_video_mode **modes;
};

namespace Graphics {
extern FrameBuffer fb;
extern bool ready;
// Serializes complete framebuffer-changing syscalls. Waiters suspend instead
// of spinning while another present copies a frame.
extern BlockingLock present_lock;
extern SpinLock draw_lock;

// Userspace pixels are byte arrays, not physical addresses. BGRA matches the
// common OSMesa output format; RGBA is provided for other renderers.
constexpr uint32_t FORMAT_BGRA8888 = 1;
constexpr uint32_t FORMAT_RGBA8888 = 2;

struct Info {
  uint64_t width;
  uint64_t height;
  uint64_t pitch;
  uint64_t bpp;
  uint64_t framebuffer_count;
  uint32_t format; // format accepted by Graphics::present
  uint32_t reserved;
};

bool init(const limine_framebuffer *framebuffer);
Info info(uint64_t count = 1);
bool supported_format(uint32_t format);

// Write a kernel-owned row fragment that was safely copied from userspace.
// x and count are in pixels; source is BGRA or RGBA bytes as selected above.
void write_pixels(uint64_t y, uint64_t x, const uint8_t *source,
                  uint64_t count, uint32_t format);

void put_pixel(uint64_t x, uint64_t y, uint32_t color);

bool fill(uint32_t color);
} // namespace Graphics
