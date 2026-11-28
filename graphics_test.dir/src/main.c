#include <stdint.h>
#include <time.h>
#include <unistd.h>

int main(void) {
  const struct timespec frame_delay = {0, 100000000};

  for (uint32_t phase = 0;; phase = (phase + 16) % 1536) {
    uint32_t red;
    uint32_t green;
    uint32_t blue;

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

    uint32_t color = (red << 16) | (green << 8) | blue;
    if (syscall(SYS_graphics_fill, color, 0, 0, 0, 0, 0) < 0) {
      const char error[] = "graphics framebuffer syscall failed\n";
      write(2, error, sizeof(error) - 1);
      for (;;) sched_yield();
    }

    nanosleep(&frame_delay, 0);
  }
}
