#include <graphics.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

static int report_error(const char *message, size_t length) {
  write(2, message, length);
  return 1;
}

// Cycle through red, yellow, green, cyan, blue, magenta, then back to red.
static uint32_t triangle_color(uint32_t frame) {
  const uint32_t phase = frame % 1536;
  uint32_t red, green, blue;

  if (phase < 256) {
    red = 255;
    green = phase;
    blue = 0;
  } else if (phase < 512) {
    red = 511 - phase;
    green = 255;
    blue = 0;
  } else if (phase < 768) {
    red = 0;
    green = 255;
    blue = phase - 512;
  } else if (phase < 1024) {
    red = 0;
    green = 1023 - phase;
    blue = 255;
  } else if (phase < 1280) {
    red = phase - 1024;
    green = 0;
    blue = 255;
  } else {
    red = 255;
    green = 0;
    blue = 1535 - phase;
  }

  return (red << 16) | (green << 8) | blue;
}

int main(void) {
  struct graphics_surface surface;
  if (graphics_surface_init(&surface, 0) < 0) {
    const char error[] = "graphics_surface_init failed\n";
    return report_error(error, sizeof(error) - 1);
  }

  if (surface.display.width < 16 || surface.display.height < 16 ||
      surface.display.width > INT32_MAX ||
      surface.display.height > INT32_MAX) {
    const char error[] = "unsupported framebuffer dimensions\n";
    graphics_surface_destroy(&surface);
    return report_error(error, sizeof(error) - 1);
  }

  const int32_t width = (int32_t)surface.display.width;
  const int32_t height = (int32_t)surface.display.height;
  const int32_t apex_x = width / 2;
  const int32_t apex_y = height / 6;
  const int32_t base_y = (height * 5) / 6;
  const int32_t left_x = width / 6;
  const int32_t right_x = (width * 5) / 6;
  const int32_t span_y = base_y - apex_y;

  const struct timespec delay = {0, 50000000}; // 50 ms, about 20 FPS.
  for (uint32_t frame = 0;; ++frame) {
    graphics_surface_clear(&surface, 0x101820);

    // Fill a large triangle with horizontal scanlines.
    for (int32_t y = apex_y; y <= base_y; ++y) {
      const int64_t offset = y - apex_y;
      const int32_t x0 = apex_x +
          (int32_t)(offset * (left_x - apex_x) / span_y);
      const int32_t x1 = apex_x +
          (int32_t)(offset * (right_x - apex_x) / span_y);
      graphics_surface_fill_rect(&surface, x0, y,
                                 (uint32_t)(x1 - x0 + 1), 1,
                                 triangle_color(frame));
    }

    // Keep the outline white so the changing fill remains easy to see.
    graphics_surface_draw_line(&surface, apex_x, apex_y, left_x, base_y,
                               0xFFFFFF);
    graphics_surface_draw_line(&surface, apex_x, apex_y, right_x, base_y,
                               0xFFFFFF);
    graphics_surface_draw_line(&surface, left_x, base_y, right_x, base_y,
                               0xFFFFFF);

    if (graphics_surface_swap_buffers(&surface) < 0) {
      const char error[] = "graphics_surface_swap_buffers failed\n";
      graphics_surface_destroy(&surface);
      return report_error(error, sizeof(error) - 1);
    }

    nanosleep(&delay, 0);
  }
}
