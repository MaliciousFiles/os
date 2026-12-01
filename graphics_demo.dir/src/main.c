#include <graphics.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

static int report_error(const char *message, size_t length) {
  write(2, message, length);
  return 1;
}

static int32_t min_i32(int32_t a, int32_t b) { return a < b ? a : b; }

// A simple rainbow cycle so the shapes are easy to tell apart.
static uint32_t color_at(uint32_t step) {
  const uint32_t phase = step % 1536;
  uint32_t r, g, b;

  if (phase < 256) {
    r = 255; g = phase; b = 0;
  } else if (phase < 512) {
    r = 511 - phase; g = 255; b = 0;
  } else if (phase < 768) {
    r = 0; g = 255; b = phase - 512;
  } else if (phase < 1024) {
    r = 0; g = 1023 - phase; b = 255;
  } else if (phase < 1280) {
    r = phase - 1024; g = 0; b = 255;
  } else {
    r = 255; g = 0; b = 1535 - phase;
  }
  return (r << 16) | (g << 8) | b;
}

static int32_t pulse_scale(uint32_t frame) {
  uint32_t t = frame % 120;
  if (t > 60) t = 120 - t;
  return 55 + (int32_t)t * 3;
}

static void draw_blooming_grid(struct graphics_surface *surface,
                               int32_t width, int32_t height,
                               uint32_t frame) {
  const int32_t cx = width / 2, cy = height / 2;
  const int32_t spacing = min_i32(width, height) / 12;
  const int32_t scale = pulse_scale(frame);
  if (spacing < 1) return;

  for (int32_t i = -12; i <= 12; ++i) {
    const int32_t offset = i * spacing * scale / 100;
    const uint32_t color = color_at(frame * 5 + (uint32_t)(i + 12) * 38);
    graphics_surface_draw_line(surface, cx + offset, 0,
                               cx + offset, height - 1, color);
    graphics_surface_draw_line(surface, 0, cy + offset,
                               width - 1, cy + offset, color);
  }

  // These rings make the grid feel like it is pushing out from a center.
  for (int32_t ring = 1; ring <= 5; ++ring) {
    const int32_t radius = min_i32(width, height) * ring * scale / 1200;
    const int32_t x[8] = {0, 71, 100, 71, 0, -71, -100, -71};
    const int32_t y[8] = {-100, -71, 0, 71, 100, 71, 0, -71};
    for (int32_t p = 0; p < 8; ++p) {
      const int32_t q = (p + 1) % 8;
      graphics_surface_draw_line(
          surface, cx + x[p] * radius / 100, cy + y[p] * radius / 100,
          cx + x[q] * radius / 100, cy + y[q] * radius / 100,
          color_at(frame * 4 + (uint32_t)ring * 90));
    }
  }
}

static void draw_mandala(struct graphics_surface *surface,
                         int32_t width, int32_t height, uint32_t frame) {
  static const int32_t dx[8] = {0, 71, 100, 71, 0, -71, -100, -71};
  static const int32_t dy[8] = {-100, -71, 0, 71, 100, 71, 0, -71};
  const int32_t cx = width / 2, cy = height / 2;
  const int32_t unit = min_i32(width, height) / 18;
  const int32_t turn = (int32_t)(frame / 3) % 8;

  for (int32_t ring = 1; ring <= 8; ++ring) {
    const int32_t radius = unit * ring;
    const uint32_t color = color_at(frame * 3 + (uint32_t)ring * 115);
    for (int32_t p = 0; p < 8; ++p) {
      const int32_t a = (p + turn) % 8;
      const int32_t b = (p + 1 + turn) % 8;
      const int32_t ax = cx + dx[a] * radius / 100;
      const int32_t ay = cy + dy[a] * radius / 100;
      const int32_t bx = cx + dx[b] * radius / 100;
      const int32_t by = cy + dy[b] * radius / 100;
      graphics_surface_draw_line(surface, ax, ay, bx, by, color);
      if (ring == 8) {
        graphics_surface_draw_line(surface, cx, cy, ax, ay, color);
      }
    }
  }

  const int32_t box = unit * (2 + (int32_t)(frame % 8));
  graphics_surface_draw_rect(surface, cx - box / 2, cy - box / 2,
                             (uint32_t)box, (uint32_t)box, 0xFFFFFF);
}

static void draw_nested_shapes(struct graphics_surface *surface,
                               int32_t width, int32_t height,
                               uint32_t frame) {
  const int32_t cx = width / 2, cy = height / 2;
  const int32_t max_radius = min_i32(width, height) * pulse_scale(frame) / 240;

  for (int32_t shape = 0; shape < 10; ++shape) {
    const int32_t radius = max_radius * (shape + 1) / 10;
    const uint32_t color = color_at(frame * 4 + (uint32_t)shape * 130);
    const int32_t left = cx - radius;
    const int32_t top = cy - radius;
    const int32_t side = radius * 2;
    if (side <= 0) continue;

    graphics_surface_draw_rect(surface, left, top, (uint32_t)side,
                               (uint32_t)side, color);
    graphics_surface_draw_line(surface, left, top, left + side, top + side,
                               color);
    graphics_surface_draw_line(surface, left + side, top, left, top + side,
                               color);
  }

  // A bright center marker helps show the animation's scale and symmetry.
  graphics_surface_fill_rect(surface, cx - 3, cy - 3, 7, 7, 0xFFFFFF);
}

int main(void) {
  struct graphics_surface surface;
  if (graphics_surface_init(&surface, 0) < 0) {
    const char error[] = "graphics_surface_init failed\n";
    return report_error(error, sizeof(error) - 1);
  }

  if (surface.display.width < 32 || surface.display.height < 32 ||
      surface.display.width > INT32_MAX ||
      surface.display.height > INT32_MAX) {
    const char error[] = "unsupported framebuffer dimensions\n";
    graphics_surface_destroy(&surface);
    return report_error(error, sizeof(error) - 1);
  }

  const int32_t width = (int32_t)surface.display.width;
  const int32_t height = (int32_t)surface.display.height;
  const struct timespec delay = {0, 50000000}; // about 20 frames per second

  for (uint32_t frame = 0;; ++frame) {
    graphics_surface_clear(&surface, 0x080D18);

    // Three scenes rotate every six seconds: expanding grid, mandala, squares.
    switch ((frame / 120) % 3) {
    case 0:
      draw_blooming_grid(&surface, width, height, frame);
      break;
    case 1:
      draw_mandala(&surface, width, height, frame);
      break;
    default:
      draw_nested_shapes(&surface, width, height, frame);
      break;
    }

    if (graphics_surface_swap_buffers(&surface) < 0) {
      const char error[] = "graphics_surface_swap_buffers failed\n";
      graphics_surface_destroy(&surface);
      return report_error(error, sizeof(error) - 1);
    }
    nanosleep(&delay, 0);
  }
}
