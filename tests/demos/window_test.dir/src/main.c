#include <string.h>
#include <time.h>
#include <unistd.h>

// Include the backend directly for this standalone test
#include "../../ports/classicube/Window_Framebuffer.c"

// Normally supplied by ClassiCube
struct _WindowEventsList WindowEvents;

// This standalone test has no ClassiCube event listeners
void Event_RaiseVoid(struct Event_Void *handlers) {
    (void)handlers;
}

// Print backend errors to the console and stop
void Process_Abort2(cc_result result, const char *message) {
    (void)result;
    write(2, message, strlen(message));
    write(2, "\n", 1);
    _exit(1);
}

static void DrawColors(struct Bitmap *bmp) {
    for (int y = 0; y < bmp->height; y++) {
        for (int x = 0; x < bmp->width; x++) {
            BitmapCol color;

            if (x < bmp->width / 3) {
                color = BitmapColor_RGB(255, 0, 0);
            } else if (x < bmp->width * 2 / 3) {
                color = BitmapColor_RGB(0, 255, 0);
            } else {
                color = BitmapColor_RGB(0, 0, 255);
            }

            // White border makes the bitmap edges visible
            if (x == 0 || y == 0 ||
                x == bmp->width - 1 || y == bmp->height - 1) {
                color = BitmapColor_RGB(255, 255, 255);
            }

            bmp->scan0[y * bmp->width + x] = color;
        }
    }
}

int main(void) {
    struct Bitmap bmp = {0};
    struct timespec delay = {3, 0};

    Window_PreInit();
    Window_Init();
    Window_Create2D(640, 480);
    Window_Show();

    int largeWidth = WindowInfo.Width;
    int largeHeight = WindowInfo.Height;

    int smallWidth = largeWidth / 2;
    int smallHeight = largeHeight / 2;

    if (smallWidth < 1) smallWidth = 1;
    if (smallHeight < 1) smallHeight = 1;

    int small = 0;

    while (1) {
        if (small) {
            Window_SetSize(smallWidth, smallHeight);
        } else {
            Window_SetSize(largeWidth, largeHeight);
        }

        Window_AllocFramebuffer(
            &bmp,
            WindowInfo.Width,
            WindowInfo.Height
        );

        DrawColors(&bmp);

        Rect2D rect = {
            0, 0, bmp.width, bmp.height
        };

        Window_DrawFramebuffer(rect, &bmp);

        // Leave the image visible for three seconds
        nanosleep(&delay, NULL);

        Window_FreeFramebuffer(&bmp);
        small = !small;
    }

    return 0;
}