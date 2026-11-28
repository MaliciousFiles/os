#pragma once

#include <cstdint>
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
inline FrameBuffer fb{};

inline bool init(const limine_framebuffer *framebuffer) {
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

  return fb.width > 0 && fb.height > 0 && fb.pitch >= fb.width * 4 &&
         fb.bpp == 32 &&
         framebuffer->memory_model == LIMINE_FRAMEBUFFER_RGB &&
         fb.red_mask_size == 8 && fb.red_mask_shift == 16 &&
         fb.green_mask_size == 8 && fb.green_mask_shift == 8 &&
         fb.blue_mask_size == 8 && fb.blue_mask_shift == 0;
}

inline void put_pixel(uint64_t x, uint64_t y, uint32_t color) {
  if (x >= fb.width || y >= fb.height) return;
  const uint64_t address = fb.address + y * fb.pitch + x * (fb.bpp / 8);
  auto *pixel = reinterpret_cast<volatile uint32_t *>(address);
  *pixel = color;
}

inline bool fill(uint32_t color) {
  if (fb.width == 0 || fb.height == 0 || fb.bpp != 32) {
    return false;
  }
  for (uint64_t y = 0; y < fb.height; ++y) {
    for (uint64_t x = 0; x < fb.width; ++x) {
      put_pixel(x, y, color);
    }
  }
  return true;
}

// operations to add next:
// - clear(color): fill the whole screen; this is the current fill() operation.
// - fill_rect(x, y, width, height, color) and draw_rect(...): clipped boxes.
// - draw_line(x0, y0, x1, y1, color): lines for simple UI and diagnostics.
// - draw_triangle(...): a filled triangle, the basic primitive for 3D rendering.
// - blit(...): copy an image or sprite, with clipping and optional transparency.
// - draw_glyph(...): draw bitmap-font characters for readable kernel output.
// - present(): copy a back buffer to the framebuffer once double buffering exists.
//
// For Minecraft, keep a 3D renderer in a separate module. It will need vertex
// transforms, triangle rasterization, a depth buffer, texture sampling, and
// alpha blending. The framebuffer is only the final pixel output; these 2D
// helpers alone do not provide Minecraft's graphics API or GPU support.
}
