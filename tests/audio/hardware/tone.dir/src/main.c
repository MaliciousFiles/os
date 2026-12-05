#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SAMPLE_RATE 48000
#define TOTAL_FRAMES SAMPLE_RATE
#define FRAMES_PER_WRITE 1024
#define AUDIO_STOP 0x00004102UL

struct StereoFrame {
  int16_t left;
  int16_t right;
};

int main(void) {
  int audio = open("/dev/audio0", O_WRONLY);
#ifdef EXPECT_NO_AUDIO
  if (audio == -1 && errno == ENODEV) {
    puts("audio endpoint unavailable as expected");
    return 0;
  }
  if (audio >= 0)
    close(audio);
  puts("expected ENODEV without AC97");
  return 1;
#else
  if (audio < 0) {
    puts("audio open failed");

    return 1;
  }

  struct StereoFrame frames[FRAMES_PER_WRITE];
  uint32_t phase = 0;
  uint32_t generated = 0;

  while (generated < TOTAL_FRAMES) {
    uint32_t count = TOTAL_FRAMES - generated;
    if (count > FRAMES_PER_WRITE)
      count = FRAMES_PER_WRITE;

    for (uint32_t i = 0; i < count; ++i) {
      // A deterministic 440 Hz square wave, duplicated into both channels.
      const int16_t sample = phase < SAMPLE_RATE / 880 ? 12000 : -12000;
      frames[i].left = sample;
      frames[i].right = sample;
      phase++;
      if (phase >= SAMPLE_RATE / 440)
        phase = 0;
    }

    const char *data = (const char *)frames;
    size_t remaining = count * sizeof(frames[0]);
    while (remaining != 0) {
      const ssize_t written = write(audio, data, remaining);
      if (written <= 0) {
        puts("audio write failed");
        close(audio);
        return 2;
      }
      data += written;
      remaining -= (size_t)written;
    }

    generated += count;
  }

  if (ioctl(audio, AUDIO_STOP, NULL) != 0) {
    puts("audio stop failed");
    close(audio);
    return 3;
  }

  if (write(audio, frames, sizeof(frames[0])) != -1 || errno != EPIPE) {
    puts("expected EPIPE after audio stop");
    close(audio);
    return 4;
  }

  if (close(audio) != 0) {
    puts("audio close failed");
    return 4;
  }

  audio = open("/dev/audio0", O_WRONLY);
  if (audio < 0 || close(audio) != 0) {
    puts("audio reopen failed");
    return 5;
  }

  puts("audio tone submitted");
  return 0;
#endif
}
