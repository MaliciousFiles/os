//#include "framebuffer.h"
// most implemented aot
/*
struct FrameBuffer {
    uint64_t  address;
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
    FrameBuffer fb;
    bool init(const limine_framebuffer *framebuffer) {
        fb.address = (uint64_t)framebuffer->address;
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

        return true;
    }

    void put_pixel(uint64_t x, uint64_t y, uint32_t color) {

    }

}*/
