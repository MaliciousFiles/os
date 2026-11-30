#include "../../minecraft/classicube/src/Bitmap.h"
#include "../../minecraft/classicube/src/Errors.h"
#include "../../minecraft/classicube/src/Window.h"
#include "../../user/libc/include/graphics.h"


/*
Set up a window framebuffer that apps can render into independently of the display. 
Give each window its own pixel buffer and dimensions, and provide basic create/resize/destroy and 
present operations. For now, presenting a window should copy or composite its buffer into the 
existing primary framebuffer. Keep the buffer and drawing work in user space where possible; 
add only the kernel interfaces needed to manage window buffers safely. Coordinate the API shape 

with the existing graphics_get_info / graphics_present calls, and leave input, decorations, and a 
full window manager out of scope unless needed for a minimal demo.



*/
struct _DisplayData DisplayInfo;
struct cc_window WindowInfo;
struct cc_window Window_Alt;

void Window_PreInit(void) {
  // TODO: Set up the framebuffer display info before ClassiCube reads options.
}

void Window_Init(void) {
  // TODO: Connect the OS input events and set the primary display dimensions.
}

void Window_Free(void) {
  // TODO: Release any framebuffer or input state owned by this backend.
}

void Window_Create2D(int width, int height) {
  // TODO: Create the launcher-sized software framebuffer.
  (void)width;
  (void)height;
}

void Window_Create3D(int width, int height) {
  // TODO: Create the in-game software framebuffer.
  (void)width;
  (void)height;
}

void Window_Destroy(void) {
  // TODO: Mark the window closed and release its render buffer.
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
}

void Window_SetSize(int width, int height) {
  // TODO: Resize the render buffer, or keep using the fixed display size.
  (void)width;
  (void)height;
}

void Window_RequestClose(void) {
  // TODO: Raise ClassiCube's window-closing event.
}

void Window_ProcessEvents(float delta) {
  // TODO: Drain keyboard/mouse events and raise ClassiCube input events.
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
  (void)title;
  (void)msg;
}

cc_result Window_OpenFileDialog(const struct OpenFileDialogArgs *args) {
  (void)args;
  return ERR_NOT_SUPPORTED;
}

cc_result Window_SaveFileDialog(const struct SaveFileDialogArgs *args) {
  (void)args;
  return ERR_NOT_SUPPORTED;
}

void Window_AllocFramebuffer(struct Bitmap *bmp, int width, int height) {
  // TODO: Allocate width*height BitmapCol pixels for the SoftGPU renderer.
  (void)bmp;
  (void)width;
  (void)height;
}

void Window_DrawFramebuffer(Rect2D rect, struct Bitmap *bmp) {
  // TODO: Send bmp->scan0 to graphics_present; rect can initially be ignored.
  // Check BitmapCol's byte order and pass a stride of bmp->width * sizeof(BitmapCol).
  (void)rect;
  (void)bmp;
}

void Window_FreeFramebuffer(struct Bitmap *bmp) {
  // TODO: Free the pixel buffer allocated by Window_AllocFramebuffer.
  (void)bmp;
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
