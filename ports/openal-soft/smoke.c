#define _POSIX_C_SOURCE 200809L

#include <AL/al.h>
#include <AL/alc.h>
#include <stdio.h>
#include <time.h>

#define RATE 48000

static ALshort tone[RATE];

static int play_once(void) {
    ALCdevice *device = alcOpenDevice("OS /dev/audio0");
    if (!device) {
        fputs("could not open the audio0 OpenAL device\n", stderr);
        return 1;
    }

    ALCcontext *context = alcCreateContext(device, NULL);
    int failed = 1;
    if (context && alcMakeContextCurrent(context)) {
        ALuint buffer = 0;
        ALuint source = 0;
        alGenBuffers(1, &buffer);
        alBufferData(buffer, AL_FORMAT_MONO16, tone, sizeof(tone), RATE);
        alGenSources(1, &source);
        alSourcei(source, AL_BUFFER, (ALint)buffer);
        alSourcePlay(source);

        if (alGetError() == AL_NO_ERROR) {
            const struct timespec delay = {0, 10000000};
            for (int i = 0; i < 300; ++i) {
                ALint state = AL_INITIAL;
                alGetSourcei(source, AL_SOURCE_STATE, &state);
                if (alGetError() != AL_NO_ERROR)
                    break;
                if (state == AL_STOPPED) {
                    failed = 0;
                    break;
                }
                if (nanosleep(&delay, NULL) != 0)
                    break;
            }
        }
        alcMakeContextCurrent(NULL);
    }
    if (context)
        alcDestroyContext(context);
    if (!alcCloseDevice(device))
        failed = 1;
    if (failed)
        fputs("OpenAL playback did not complete cleanly\n", stderr);
    return failed;
}

int main(void) {
    for (int i = 0; i < RATE; ++i)
        tone[i] = (i * 880 / RATE) % 2 == 0 ? 12000 : -12000;

    if (play_once() || play_once())
        return 1;
    puts("audio0 OpenAL playback and reopen passed; check the QEMU capture");
    return 0;
}
