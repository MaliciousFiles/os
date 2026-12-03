#include <graphics.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#include "badapple.h"

static int fail(const char *message, size_t length) {
  write(2, message, length);
  return 1;
}

int main(void) {
  struct graphics_surface surface;
  if (graphics_surface_init(&surface, 0) < 0)
    return fail("demo2: graphics_surface_init failed\n",
                sizeof("demo2: graphics_surface_init failed\n") - 1);

  const int32_t width = (int32_t)surface.display.width;
  const int32_t height = (int32_t)surface.display.height;
  int32_t scale = width / WIDTH;
  if (height / HEIGHT < scale) scale = height / HEIGHT;
  if (scale < 1) {
    graphics_surface_destroy(&surface);
    return fail("demo2: display is too small\n",
                sizeof("demo2: display is too small\n") - 1);
  }

  const int32_t image_width = WIDTH * scale;
  const int32_t image_height = HEIGHT * scale;
  const int32_t left = (width - image_width) / 2;
  const int32_t top = (height - image_height) / 2;
  const struct timespec delay = {0, 16666667}; // about 60 frames per second.

  graphics_surface_clear(&surface, 0x000000);
  if (graphics_surface_present(&surface) < 0) {
    graphics_surface_destroy(&surface);
    return fail("demo2: graphics present failed\n",
                sizeof("demo2: graphics present failed\n") - 1);
  }

  for (uint32_t frame = 0; frame < FRAME_COUNT; ++frame) {
    graphics_surface_fill_rect(&surface, left, top,
                               (uint32_t)image_width,
                               (uint32_t)image_height, 0x000000);
    for (int32_t source_y = 0; source_y < HEIGHT; ++source_y) {
      for (int32_t x = 0; x < WIDTH; ++x) {
        const uint32_t bit = (uint32_t)source_y * WIDTH + (uint32_t)x;
        if (frames[frame][bit / 8] & (uint8_t)(0x80u >> (bit % 8))) {
          const int32_t pixel_x = left + x * scale;
          for (int32_t dy = 0; dy < scale; ++dy) {
            uint32_t *row = (uint32_t *)(surface.pixels +
                (size_t)(top + source_y * scale + dy) * surface.stride);
            for (int32_t dx = 0; dx < scale; ++dx)
              row[pixel_x + dx] = 0xFFFFFFFF;
          }
        }
      }
    }
    if (graphics_surface_present_rect(&surface, (uint32_t)left,
                                      (uint32_t)top,
                                      (uint32_t)image_width,
                                      (uint32_t)image_height) < 0) {
      graphics_surface_destroy(&surface);
      return fail("demo2: graphics present failed\n",
                  sizeof("demo2: graphics present failed\n") - 1);
    }
    if (frame == 0) {
      const char started[] = "Bad Apple started\n";
      write(1, started, sizeof(started) - 1);
    }
    nanosleep(&delay, 0);
  }

  graphics_surface_destroy(&surface);
  const char complete[] = "Bad Apple finished\n";
  write(1, complete, sizeof(complete) - 1);
  return 0;
}
