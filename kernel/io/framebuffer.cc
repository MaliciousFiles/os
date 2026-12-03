#include "framebuffer.h"

namespace Graphics {

FrameBuffer fb{};
bool ready = false;
BlockingLock present_lock{};
SpinLock draw_lock{};

bool init(const limine_framebuffer *framebuffer) {
  fb = {};
  ready = false;
  if (framebuffer == nullptr || framebuffer->address == nullptr) return false;

  fb.address = reinterpret_cast<uint64_t>(framebuffer->address);
  fb.width = framebuffer->width;
  fb.height = framebuffer->height;
  fb.pitch = framebuffer->pitch;
  fb.bpp = framebuffer->bpp;
  fb.red_mask_size = framebuffer->red_mask_size;
  fb.red_mask_shift = framebuffer->red_mask_shift;
  fb.green_mask_size = framebuffer->green_mask_size;
  fb.green_mask_shift = framebuffer->green_mask_shift;
  fb.blue_mask_size = framebuffer->blue_mask_size;
  fb.blue_mask_shift = framebuffer->blue_mask_shift;
  for (uint8_t i = 0; i < sizeof(fb.unused); ++i) {
    fb.unused[i] = framebuffer->unused[i];
  }
  fb.edid_size = framebuffer->edid_size;
  fb.mode_count = framebuffer->mode_count;
  fb.modes = framebuffer->modes;

  if (fb.width == 0 || fb.height == 0 || fb.width > UINT64_MAX / 4 ||
      fb.pitch < fb.width * 4 || fb.height > UINT64_MAX / fb.pitch ||
      fb.address > UINT64_MAX - fb.pitch * fb.height) return false;

  ready = fb.bpp == 32 &&
          framebuffer->memory_model == LIMINE_FRAMEBUFFER_RGB &&
          fb.red_mask_size == 8 && fb.red_mask_shift == 16 &&
          fb.green_mask_size == 8 && fb.green_mask_shift == 8 &&
          fb.blue_mask_size == 8 && fb.blue_mask_shift == 0;
  return ready;
}

Info info(uint64_t count) {
  return {fb.width, fb.height, fb.pitch, fb.bpp, count,
          FORMAT_BGRA8888, 0};
}

bool supported_format(uint32_t format) {
  return format == FORMAT_BGRA8888 || format == FORMAT_RGBA8888;
}

void write_pixels(uint64_t y, uint64_t x, const uint8_t *source,
                  uint64_t count, uint32_t format) {
  if (!ready || y >= fb.height || x >= fb.width ||
      count > fb.width - x || !supported_format(format)) return;
  LockGuard guard{draw_lock};
  auto *destination = reinterpret_cast<volatile uint32_t *>(fb.address + y * fb.pitch + x * 4);
  for (uint64_t i = 0; i < count; ++i) {
    const uint8_t *p = source + i * 4;
    const uint8_t r = p[format == FORMAT_BGRA8888 ? 2 : 0];
    const uint8_t g = p[1];
    const uint8_t b = p[format == FORMAT_BGRA8888 ? 0 : 2];
    destination[i] = (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
  }
}

void put_pixel(uint64_t x, uint64_t y, uint32_t color) {
  if (!ready || x >= fb.width || y >= fb.height) return;
  LockGuard guard{draw_lock};
  const uint64_t address = fb.address + y * fb.pitch + x * (fb.bpp / 8);
  auto *pixel = reinterpret_cast<volatile uint32_t *>(address);
  *pixel = color;
}

bool fill(uint32_t color) {
  if (!ready) return false;
  for (uint64_t y = 0; y < fb.height; ++y) {
    LockGuard guard{draw_lock};
    for (uint64_t x = 0; x < fb.width; ++x) {
      const uint64_t address = fb.address + y * fb.pitch + x * 4;
      *reinterpret_cast<volatile uint32_t *>(address) = color;
    }
  }
  return true;
}

} // namespace Graphics
