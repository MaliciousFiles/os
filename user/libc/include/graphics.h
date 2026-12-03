#pragma once

#include <stddef.h>
#include <stdint.h>

// Byte ordering in the source image. BGRA is the usual OSMesa byte layout on
// little-endian x86 when created with OSMESA_BGRA.
#define GRAPHICS_FORMAT_BGRA8888 1u
#define GRAPHICS_FORMAT_RGBA8888 2u

struct graphics_info {
  uint64_t width;
  uint64_t height;
  uint64_t pitch; // framebuffer bytes per row; source rows use the stride passed to present
  uint64_t bpp;
  uint64_t framebuffer_count; // currently the kernel exposes the primary display only
  uint32_t format; // preferred source format
  uint32_t reserved;
};

int graphics_get_info(struct graphics_info *info);

// Copy a complete image to the primary framebuffer. stride is source bytes per
// row; 
int graphics_present(const void *pixels, size_t stride, uint32_t format);

// Present a rectangle from a full source surface. The source pointer addresses
// the top-left of the full surface; x/y select the rectangle within it.
// Out-of-bounds rectangles fail with EINVAL; a zero-sized rectangle is a no-op.
int graphics_present_rect(const void *pixels, size_t stride, uint32_t format,
                          uint32_t x, uint32_t y, uint32_t width,
                          uint32_t height);

struct graphics_surface {
  struct graphics_info display;
  uint8_t *pixels;
  size_t stride;
  size_t size;
  size_t mapping_size;
  uint32_t format;
};

// Allocate a framebuffer-sized, writable userspace surface. Pass format 0 to
// use the display's preferred format. Large surfaces use mmap, not malloc.
int graphics_surface_init(struct graphics_surface *surface, uint32_t format);
void graphics_surface_destroy(struct graphics_surface *surface);

// Colors are 0xRRGGBB; pixel writes set base to fully opaque.
void graphics_surface_clear(struct graphics_surface *surface, uint32_t rgb);
void graphics_surface_put_pixel(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t rgb);
void graphics_surface_fill_rect(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t width, uint32_t height,
                                uint32_t rgb);
void graphics_surface_draw_rect(struct graphics_surface *surface, int32_t x,
                                int32_t y, uint32_t width, uint32_t height,
                                uint32_t rgb);
void graphics_surface_draw_line(struct graphics_surface *surface, int32_t x0,
                                int32_t y0, int32_t x1, int32_t y1,
                                uint32_t rgb);

// Copy a source image into the surface, clipping it to the destination.
// Source format must be GRAPHICS_FORMAT_BGRA8888 or GRAPHICS_FORMAT_RGBA8888.
int graphics_surface_blit(struct graphics_surface *surface, int32_t x,
                          int32_t y, const void *source,
                          uint32_t source_width, uint32_t source_height,
                          size_t source_stride, uint32_t source_format);

// Present the whole surface to the primary framebuffer. This is the operation
// a GLFW/LWJGL swap-buffers hook should call for an OSMesa-rendered surface.
int graphics_surface_present(struct graphics_surface *surface);
int graphics_surface_present_rect(struct graphics_surface *surface,
                                  uint32_t x, uint32_t y, uint32_t width,
                                  uint32_t height);
int graphics_surface_swap_buffers(struct graphics_surface *surface);
