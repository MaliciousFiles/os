SHELL := /bin/sh
ROOT := $(abspath ../../..)
TESTS_DIR := tests/audio/hardware
INIT := tone.dir/sbin/init
WAV := $(ROOT)/build/audio-hardware/tone.wav
CC ?= gcc

LIBC := $(wildcard $(ROOT)/user/libc/*.c $(ROOT)/user/libc/*.S)
TESTING := $(wildcard $(ROOT)/user/testing/*.S)
HEADERS := $(wildcard $(ROOT)/user/libc/include/*.h $(ROOT)/user/libc/include/sys/*.h $(ROOT)/user/testing/*.h)
CFLAGS := -O2 -Wall -Werror -ffreestanding -fno-pie -fno-stack-protector \
          -fcf-protection=none -fno-asynchronous-unwind-tables \
          -fno-tree-loop-distribute-patterns -I$(ROOT)/user/libc/include \
          -I$(ROOT)/user/testing
LDFLAGS := -static -nostdlib -no-pie -s -Wl,--build-id=none \
           -Wl,-z,noexecstack -Wl,-z,noseparate-code

.PHONY: all run clean
all: $(INIT)

$(INIT): tone.dir/src/main.c $(LIBC) $(TESTING) $(HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LIBC) $(TESTING)

run: $(INIT)
	@mkdir -p $(dir $(WAV))
	rm -f $(WAV)
	$(MAKE) -C $(ROOT) -s tone.test TESTS_DIR=$(TESTS_DIR) AUDIO_WAV=$(WAV) QEMU_TIMEOUT=20
	python3 validate_wav.py $(WAV)

clean:
	rm -f $(INIT) $(WAV)
	rm -rf $(ROOT)/build/$(TESTS_DIR)
