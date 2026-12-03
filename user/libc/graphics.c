#include <errno.h>
#include "include/graphics.h"
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#define GRAPHICS_PAGE_SIZE 4096u

static int valid_surface(const struct graphics_surface *surface) {
  if (surface == NULL || surface->pixels == NULL ||
      surface->display.width == 0 || surface->display.height == 0 ||
      surface->display.width > SIZE_MAX / 4) return 0;
  size_t row_bytes = (size_t)surface->display.width * 4;
  return surface->stride >= row_bytes &&
         surface->display.height <= SIZE_MAX / surface->stride &&
         surface->stride * (size_t)surface->display.height <= surface->size;
}

static void store_rgb(uint8_t *pixel, uint32_t rgb, uint32_t format) {
  const uint8_t red = (uint8_t)(rgb >> 16);
  const uint8_t green = (uint8_t)(rgb >> 8);
  const uint8_t blue = (uint8_t)rgb;
  // if its not we kinda fried lowk
  if (format == GRAPHICS_FORMAT_BGRA8888) {
    pixel[0] = blue;
    pixel[1] = green;
    pixel[2] = red;
  } else {
    pixel[0] = red;
    pixel[1] = green;
    pixel[2] = blue;
  }
  pixel[3] = 0xff;
}

int graphics_surface_init(struct graphics_surface *surface, uint32_t format) {
  if (surface == NULL) {
    errno = EINVAL;
    return -1;
  }
  memset(surface, 0, sizeof(*surface));
  if (graphics_get_info(&surface->display) < 0) return -1;

  if (format == 0) format = surface->display.format;
  if ((format != GRAPHICS_FORMAT_BGRA8888 &&
       format != GRAPHICS_FORMAT_RGBA8888) ||
      surface->display.width == 0 || surface->display.height == 0 ||
      surface->display.width > SIZE_MAX / 4) {
    errno = EINVAL;
    return -1;
  }

  surface->stride = (size_t)surface->display.width * 4;
  if (surface->display.height > SIZE_MAX / surface->stride) {
    errno = EOVERFLOW;
    return -1;
  }
  surface->size = surface->stride * (size_t)surface->display.height;
  if (surface->size > SIZE_MAX - (GRAPHICS_PAGE_SIZE - 1)) {
    errno = EOVERFLOW;
    return -1;
  }
  surface->mapping_size =
      (surface->size + GRAPHICS_PAGE_SIZE - 1) & ~(size_t)(GRAPHICS_PAGE_SIZE - 1);
  surface->pixels = mmap(NULL, surface->mapping_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (surface->pixels == MAP_FAILED) {
    surface->pixels = NULL;
    return -1;
  }
  surface->format = format;
  memset(surface->pixels, 0, surface->size);
  return 0;
}

void graphics_surface_destroy(struct graphics_surface *surface) {
  if (surface == NULL) return;
  if (surface->pixels != NULL && surface->mapping_size != 0)
    munmap(surface->pixels, surface->mapping_size);
  memset(surface, 0, sizeof(*surface));
}

void graphics_surface_clear(struct graphics_surface *surface, uint32_t rgb) {
  if (!valid_surface(surface)) return;
  for (uint64_t y = 0; y < surface->display.height; ++y) {
    uint8_t *row = surface->pixels + y * surface->stride;
    for (uint64_t x = 0; x < surface->display.width; ++x)
      store_rgb(row + x * 4, rgb, surface->format);
  }
}

void graphics_surface_put_pixel(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t rgb) {
  if (!valid_surface(surface) || x < 0 || y < 0 ||
      (uint64_t)x >= surface->display.width ||
      (uint64_t)y >= surface->display.height) return;
  store_rgb(surface->pixels + (size_t)y * surface->stride + (size_t)x * 4,
            rgb, surface->format);
}

void graphics_surface_fill_rect(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t width, uint32_t height,
                                uint32_t rgb) {
  if (!valid_surface(surface) || width == 0 || height == 0) return;
  int64_t left = x, top = y;
  int64_t right = left + width, bottom = top + height;
  if (left < 0) left = 0;
  if (top < 0) top = 0;
  if (right > (int64_t)surface->display.width)
    right = (int64_t)surface->display.width;
  if (bottom > (int64_t)surface->display.height)
    bottom = (int64_t)surface->display.height;
  if (left >= right || top >= bottom) return;

  for (int64_t row = top; row < bottom; ++row) {
    uint8_t *pixel = surface->pixels + (size_t)row * surface->stride + (size_t)left * 4;
    for (int64_t column = left; column < right; ++column, pixel += 4)
      store_rgb(pixel, rgb, surface->format);
  }
}

void graphics_surface_draw_rect(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t width, uint32_t height,
                                uint32_t rgb) {
  if (!valid_surface(surface) || width == 0 || height == 0) return;
  graphics_surface_fill_rect(surface, x, y, width, 1, rgb);
  if (height > 1) {
    int64_t bottom = (int64_t)y + height - 1;
    if (bottom <= INT32_MAX)
      graphics_surface_fill_rect(surface, x, (int32_t)bottom, width, 1, rgb);
  }
  graphics_surface_fill_rect(surface, x, y, 1, height, rgb);
  if (width > 1) {
    int64_t right = (int64_t)x + width - 1;
    if (right <= INT32_MAX)
      graphics_surface_fill_rect(surface, (int32_t)right, y, 1, height, rgb);
  }
}

static unsigned line_outcode(double x, double y, double max_x, double max_y) {
  unsigned code = 0;
  if (x < 0) code |= 1;
  else if (x > max_x) code |= 2;
  if (y < 0) code |= 4;
  else if (y > max_y) code |= 8;
  return code;
}

void graphics_surface_draw_line(struct graphics_surface *surface, int32_t x0,
                                int32_t y0, int32_t x1, int32_t y1,
                                uint32_t rgb) {
  if (!valid_surface(surface)) return;
  double ax = x0, ay = y0, bx = x1, by = y1;
  const double max_x = (double)surface->display.width - 1;
  const double max_y = (double)surface->display.height - 1;
  for (;;) {
    unsigned a = line_outcode(ax, ay, max_x, max_y);
    unsigned b = line_outcode(bx, by, max_x, max_y);
    if (!(a | b)) break;
    if (a & b) return;
    unsigned outside = a ? a : b;
    double x, y;
    if (outside & 8) {
      if (by == ay) return;
      x = ax + (bx - ax) * (max_y - ay) / (by - ay);
      y = max_y;
    } else if (outside & 4) {
      if (by == ay) return;
      x = ax + (bx - ax) * (0 - ay) / (by - ay);
      y = 0;
    } else if (outside & 2) {
      if (bx == ax) return;
      y = ay + (by - ay) * (max_x - ax) / (bx - ax);
      x = max_x;
    } else {
      if (bx == ax) return;
      y = ay + (by - ay) * (0 - ax) / (bx - ax);
      x = 0;
    }
    if (outside == a) { ax = x; ay = y; }
    else { bx = x; by = y; }
  }

  int64_t ix0 = (int64_t)(ax + 0.5), iy0 = (int64_t)(ay + 0.5);
  int64_t ix1 = (int64_t)(bx + 0.5), iy1 = (int64_t)(by + 0.5);
  int64_t dx = ix1 > ix0 ? ix1 - ix0 : ix0 - ix1;
  int64_t sx = ix0 < ix1 ? 1 : -1;
  int64_t dy = iy1 > iy0 ? iy0 - iy1 : iy1 - iy0;
  int64_t sy = iy0 < iy1 ? 1 : -1;
  int64_t error = dx + dy;
  for (;;) {
    graphics_surface_put_pixel(surface, (int32_t)ix0, (int32_t)iy0, rgb);
    if (ix0 == ix1 && iy0 == iy1) break;
    int64_t twice_error = 2 * error;
    if (twice_error >= dy) { error += dy; ix0 += sx; }
    if (twice_error <= dx) { error += dx; iy0 += sy; }
  }
}

int graphics_surface_blit(struct graphics_surface *surface, int32_t x,
                          int32_t y, const void *source,
                          uint32_t source_width, uint32_t source_height,
                          size_t source_stride, uint32_t source_format) {
  if (!valid_surface(surface) || source == NULL ||
      (source_format != GRAPHICS_FORMAT_BGRA8888 &&
       source_format != GRAPHICS_FORMAT_RGBA8888) ||
      source_width > SIZE_MAX / 4 ||
      source_stride < (size_t)source_width * 4) {
    errno = EINVAL;
    return -1;
  }
  if (source_width == 0 || source_height == 0) return 0;
  const size_t source_row_bytes = (size_t)source_width * 4;
  if (source_height - 1 > (SIZE_MAX - source_row_bytes) / source_stride) {
    errno = EOVERFLOW;
    return -1;
  }

  int64_t dst_x = x, dst_y = y, src_x = 0, src_y = 0;
  if (dst_x < 0) { src_x = -dst_x; dst_x = 0; }
  if (dst_y < 0) { src_y = -dst_y; dst_y = 0; }
  if (src_x >= source_width || src_y >= source_height ||
      dst_x >= (int64_t)surface->display.width ||
      dst_y >= (int64_t)surface->display.height) return 0;
  uint64_t copy_width = source_width - (uint64_t)src_x;
  uint64_t copy_height = source_height - (uint64_t)src_y;
  if (copy_width > surface->display.width - (uint64_t)dst_x)
    copy_width = surface->display.width - (uint64_t)dst_x;
  if (copy_height > surface->display.height - (uint64_t)dst_y)
    copy_height = surface->display.height - (uint64_t)dst_y;

  const uint8_t *source_bytes = source;
  for (uint64_t row = 0; row < copy_height; ++row) {
    const uint8_t *src = source_bytes + (size_t)(src_y + row) * source_stride +
                         (size_t)src_x * 4;
    uint8_t *dst = surface->pixels + (size_t)(dst_y + row) * surface->stride +
                   (size_t)dst_x * 4;
    if (source_format == surface->format) {
      memcpy(dst, src, (size_t)copy_width * 4);
    } else {
      for (uint64_t column = 0; column < copy_width; ++column) {
        dst[column * 4 + 0] = src[column * 4 + 2];
        dst[column * 4 + 1] = src[column * 4 + 1];
        dst[column * 4 + 2] = src[column * 4 + 0];
        dst[column * 4 + 3] = src[column * 4 + 3];
      }
    }
  }
  return 0;
}

int graphics_surface_present(struct graphics_surface *surface) {
  if (!valid_surface(surface)) {
    errno = EINVAL;
    return -1;
  }
  return graphics_present(surface->pixels, surface->stride, surface->format);
}

int graphics_surface_present_rect(struct graphics_surface *surface,
                                  uint32_t x, uint32_t y, uint32_t width,
                                  uint32_t height) {
  if (!valid_surface(surface)) {
    errno = EINVAL;
    return -1;
  }
  return graphics_present_rect(surface->pixels, surface->stride,
                               surface->format, x, y, width, height);
}

int graphics_surface_swap_buffers(struct graphics_surface *surface) {
  // reasonable for now will change later?
  return graphics_surface_present(surface);
}
