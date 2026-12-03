#include "../../minecraft/classicube/src/Bitmap.h"
#include "../../minecraft/classicube/src/Errors.h"
#include "../../minecraft/classicube/src/Event.h"
#include "../../minecraft/classicube/src/Platform.h"
#include "../../minecraft/classicube/src/Window.h"
#include "../../user/libc/include/graphics.h"

#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

/*
Set up a window framebuffer that apps can render into independently of the display.
Give each window its own pixel buffer and dimensions, and provide basic create/resize/destroy and
present operations. For now, presenting a window should copy or composite its buffer into the
existing primary framebuffer. Keep the buffer and drawing work in user space where possible;
add only the kernel interfaces needed to manage window buffers safely. Coordinate the API shape

with the existing graphics_get_info / graphics_present calls, and leave input, decorations, and a
full window manager out of scope unless needed for a minimal demo.
*/

// my code only works if the pixels are 32 bit BGRA, so stop the build if they arent
#if defined(BITMAP_16BPP) || BITMAPCOLOR_B_SHIFT != 0 || BITMAPCOLOR_R_SHIFT != 16
#error This framebuffer backend expects 32-bit BGRA pixels.
#endif

struct _DisplayData DisplayInfo;
struct cc_window WindowInfo;
struct cc_window Window_Alt;

// this is the big screen sized buffer, the game picture gets copied into it
static struct graphics_surface screen;

// 1 if the screen buffer has been made, 0 if not
static int screen_ready = 0;

// makes the screen buffer and fills in DisplayInfo
// it only does it once, if its already done it just returns
static void setup_display(void) {
    if (screen_ready == 1) {
        return;
    }

    int result = graphics_surface_init(&screen, GRAPHICS_FORMAT_BGRA8888);
    if (result < 0) {
        Process_Abort("Could not create the display surface");
        return;
    }

    // the display size is unsigned but DisplayInfo uses int
    // so check it fits in an int first
    if (screen.display.width > INT_MAX) {
        graphics_surface_destroy(&screen);
        Process_Abort("Display dimensions are too large");
        return;
    }
    if (screen.display.height > INT_MAX) {
        graphics_surface_destroy(&screen);
        Process_Abort("Display dimensions are too large");
        return;
    }

    screen_ready = 1;

    DisplayInfo.Width = (int)screen.display.width;
    DisplayInfo.Height = (int)screen.display.height;
    DisplayInfo.Depth = (int)screen.display.bpp;
    DisplayInfo.ScaleX = 1.0f;
    DisplayInfo.ScaleY = 1.0f;
    DisplayInfo.FullRedraw = true;
}

void Window_PreInit(void) {
  // TODO: Set up the framebuffer display info before ClassiCube reads options.
  setup_display();
}

void Window_Init(void) {
  // TODO: Connect the OS input events and set the primary display dimensions.
  // input is out of scope so i only set up the display here
  setup_display();
}

void Window_Free(void) {
  // TODO: Release any framebuffer or input state owned by this backend.
  // Window_Destroy already frees the screen buffer so just call that
  Window_Destroy();
}

// sets the window size but makes sure it isnt too small or bigger than the screen
static void set_window_size(int width, int height) {
    if (width < 1) {
        width = 1;
    }
    if (height < 1) {
        height = 1;
    }
    if (width > DisplayInfo.Width) {
        width = DisplayInfo.Width;
    }
    if (height > DisplayInfo.Height) {
        height = DisplayInfo.Height;
    }

    WindowInfo.Width = width;
    WindowInfo.Height = height;
}

// Create2D and Create3D do the same thing so they both call this
// is_3d tells it which one it is
static void create_window(int width, int height, cc_bool is_3d) {
    setup_display();
    set_window_size(width, height);

    WindowInfo.Exists = true;
    WindowInfo.Focused = true;
    WindowInfo.Inactive = false;
    WindowInfo.Is3D = is_3d;
    WindowInfo.UIScaleX = DEFAULT_UI_SCALE_X;
    WindowInfo.UIScaleY = DEFAULT_UI_SCALE_Y;

    // start with a black screen
    graphics_surface_clear(&screen, 0x000000);

    // tell the game the window was made
    Event_RaiseVoid(&WindowEvents.Created);
}

void Window_Create2D(int width, int height) {
  // TODO: Create the launcher-sized software framebuffer.
  create_window(width, height, false);
}

void Window_Create3D(int width, int height) {
  // TODO: Create the in-game software framebuffer.
  create_window(width, height, true);
}

void Window_Destroy(void) {
  // TODO: Mark the window closed and release its render buffer.
  WindowInfo.Exists = false;
  WindowInfo.Focused = false;
  memset(&WindowInfo.Handle, 0, sizeof(WindowInfo.Handle));

  // only destroy the screen buffer if it was actually made
  if (screen_ready == 1) {
      graphics_surface_destroy(&screen);
      screen_ready = 0;
  }

  // the game frees its own bitmap with Window_FreeFramebuffer so i dont do it here
}

void Window_SetTitle(const cc_string *title) {
  // TODO: Probably just ignore this; there isn't a desktop title bar.
  (void)title;
}

void Clipboard_GetText(cc_string *value) {
  // TODO: Hook up the OS clipboard if one exists.
  (void)value;
}

void Clipboard_SetText(const cc_string *value) {
  // TODO: Same deal for copying text out.
  (void)value;
}

int Window_GetWindowState(void) { return WINDOW_STATE_NORMAL; }

cc_result Window_EnterFullscreen(void) { return ERR_NOT_SUPPORTED; }

cc_result Window_ExitFullscreen(void) { return ERR_NOT_SUPPORTED; }

int Window_IsObscured(void) { return 0; }

void Window_Show(void) {
  // TODO: Make the framebuffer output active if the OS has display focus.
  if (WindowInfo.Exists == false) {
      return;
  }

  // ask the game to draw a new frame
  Event_RaiseVoid(&WindowEvents.RedrawNeeded);
}

void Window_SetSize(int width, int height) {
  // TODO: Resize the render buffer, or keep using the fixed display size.
  if (WindowInfo.Exists == false) {
      return;
  }

  int old_width = WindowInfo.Width;
  int old_height = WindowInfo.Height;

  set_window_size(width, height);

  // only tell the game if the size actually changed
  // the game makes a new bitmap when it gets this event
  if (old_width != WindowInfo.Width || old_height != WindowInfo.Height) {
      Event_RaiseVoid(&WindowEvents.Resized);
  }
}

void Window_RequestClose(void) {
  // TODO: Raise ClassiCube's window-closing event.
  if (WindowInfo.Exists == false) {
      return;
  }

  Event_RaiseVoid(&WindowEvents.Closing);

  // this sets Exists to false so the game loop stops
  Window_Destroy();
}

void Window_ProcessEvents(float delta) {
  // TODO: Drain keyboard/mouse events and raise ClassiCube input events.
  // input is out of scope for now
  (void)delta;
}

// Gamepads can stay empty until the OS has a gamepad input path.
void Gamepads_PreInit(void) {}

void Gamepads_Init(void) {}

void Gamepads_Process(float delta) { (void)delta; }

void Cursor_SetPosition(int x, int y) {
  // TODO: Move or recenter the cursor when mouse-look is enabled.
  (void)x;
  (void)y;
}

void Window_ShowDialog(const char *title, const char *msg) {
  // TODO: Log this to the kernel console until the game UI can show dialogs.
  // there is no dialog box so just print the title and message to the log
  // check for NULL first so it doesnt crash
  if (title != NULL) {
      Platform_LogConst(title);
  }
  if (msg != NULL) {
      Platform_LogConst(msg);
  }
}

cc_result Window_OpenFileDialog(const struct OpenFileDialogArgs *args) {
  (void)args;
  return ERR_NOT_SUPPORTED;
}

cc_result Window_SaveFileDialog(const struct SaveFileDialogArgs *args) {
  (void)args;
  return ERR_NOT_SUPPORTED;
}

// works out how many bytes the bitmap needs
// mmap gives memory in 4096 byte pages so round up to a whole page
static size_t get_framebuffer_size(int width, int height) {
    if (width <= 0 || height <= 0) {
        Process_Abort("Invalid framebuffer dimensions");
        return 0;
    }

    size_t page_size = 4096;
    size_t bytes_per_row = (size_t)width * sizeof(BitmapCol);

    // make sure rows * height wont be too big for size_t
    if ((size_t)height > (SIZE_MAX - page_size) / bytes_per_row) {
        Process_Abort("Framebuffer is too large");
        return 0;
    }

    size_t total_bytes = bytes_per_row * (size_t)height;

    // round up to the next page
    size_t pages = total_bytes / page_size;
    if (total_bytes % page_size != 0) {
        pages = pages + 1;
    }

    return pages * page_size;
}

void Window_AllocFramebuffer(struct Bitmap *bmp, int width, int height) {
  // TODO: Allocate width*height BitmapCol pixels for the SoftGPU renderer.
  size_t size = get_framebuffer_size(width, height);

  // i use mmap instead of malloc because the malloc heap on the OS is small
  BitmapCol *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  if (pixels == MAP_FAILED) {
      Process_Abort("Could not allocate the window framebuffer");
      return;
  }

  // set all the pixels to 0 (black)
  memset(pixels, 0, size);

  bmp->scan0 = pixels;
  bmp->width = width;
  bmp->height = height;
}

void Window_DrawFramebuffer(Rect2D rect, struct Bitmap *bmp) {
  // TODO: Send bmp->scan0 to graphics_present; rect can initially be ignored.
  // Check BitmapCol's byte order and pass a stride of bmp->width * sizeof(BitmapCol).
  // the byte order is checked by the #error at the top of the file
  (void)rect;

  // dont draw if theres nothing to draw to or nothing to draw
  if (WindowInfo.Exists == false) {
      return;
  }
  if (screen_ready == 0) {
      return;
  }
  if (bmp == NULL) {
      return;
  }
  if (bmp->scan0 == NULL) {
      return;
  }
  if (bmp->width <= 0 || bmp->height <= 0) {
      return;
  }

  // clear the screen first so the area around a small window is black
  graphics_surface_clear(&screen, 0x000000);

  // stride is how many bytes are in one row of the bitmap
  size_t stride = (size_t)bmp->width * sizeof(BitmapCol);

  // copy the game picture to the top left of the screen
  // if the picture is bigger than the screen it gets cut off
  int result = graphics_surface_blit(&screen, 0, 0, bmp->scan0, bmp->width, bmp->height, stride, GRAPHICS_FORMAT_BGRA8888);
  if (result < 0) {
      Process_Abort("Could not copy the window framebuffer");
      return;
  }

  // send the whole screen to the display
  result = graphics_surface_present(&screen);
  if (result < 0) {
      Process_Abort("Could not present the window framebuffer");
      return;
  }
}

void Window_FreeFramebuffer(struct Bitmap *bmp) {
  // TODO: Free the pixel buffer allocated by Window_AllocFramebuffer.
  if (bmp == NULL) {
      return;
  }
  if (bmp->scan0 == NULL) {
      return;
  }

  // work out the same size that was used in Window_AllocFramebuffer
  size_t size = get_framebuffer_size(bmp->width, bmp->height);

  int result = munmap(bmp->scan0, size);
  if (result < 0) {
      Process_Abort("Could not free the window framebuffer");
      return;
  }

  bmp->scan0 = NULL;
  bmp->width = 0;
  bmp->height = 0;
}

void OnscreenKeyboard_Open(struct OpenKeyboardArgs *args) { (void)args; }

void OnscreenKeyboard_SetText(const cc_string *text) { (void)text; }

void OnscreenKeyboard_Close(void) {}

void Window_LockLandscapeOrientation(cc_bool lock) { (void)lock; }

void Window_EnableRawMouse(void) {
  // TODO: Hide/recenter the cursor and enable relative mouse events.
}

void Window_UpdateRawMouse(void) {
  // TODO: Forward accumulated relative mouse movement to ClassiCube.
}

void Window_DisableRawMouse(void) {
  // TODO: Restore the normal cursor and stop relative mouse events.
}