#include "../../probe.h"
#include <graphics.h>
#include <errno.h>

int main(void) {
    struct graphics_info info;
    CHECK("graphics_info", graphics_get_info(&info) == 0 && info.width && info.height && info.bpp == 32 && info.pitch >= info.width * 4);
    for (int format = 1; format <= 2; ++format) {
        struct graphics_surface s;
        int ok = graphics_surface_init(&s, format) == 0;
        CHECK("graphics_surface_allocate", ok);
        if (!ok) continue;
        graphics_surface_clear(&s, 0x204060);
        CHECK("graphics_full_present", graphics_surface_present(&s) == 0);
        graphics_surface_fill_rect(&s, 0, 0, 16, 16, 0xff0000);
        CHECK("graphics_dirty_present", graphics_surface_present_rect(&s, 0, 0, 16, 16) == 0);
        CHECK("graphics_bad_format", graphics_present(s.pixels, s.stride, 99) == -1 && errno == EINVAL);
        CHECK("graphics_short_stride", graphics_present(s.pixels, 1, format) == -1 && errno == EINVAL);
        CHECK("graphics_bounds", graphics_present_rect(s.pixels, s.stride, format, s.display.width, 0, 1, 1) == -1 && errno == EINVAL);
        graphics_surface_destroy(&s);
    }
    DEFER("graphics_pixel_readback_visual_correctness_and_frame_pacing");
    DEFER("graphics_lwjgl_jni_gl_context_textures_shaders_window_layer");
    return finish();
}
