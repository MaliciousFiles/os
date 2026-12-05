SHELL := /bin/sh
ROOT := $(abspath ../../..)
TESTS_DIR := tests/audio/hardware
TONE_SOURCE := tone.dir/src/main.c
INITS := tone.dir/sbin/init no_audio.dir/sbin/init
RESULTS := $(ROOT)/build/$(TESTS_DIR)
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
all: $(INITS)

no_audio.dir/sbin/init: CPPFLAGS += -DEXPECT_NO_AUDIO
$(INITS): $(TONE_SOURCE) $(LIBC) $(TESTING) $(HEADERS) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LIBC) $(TESTING)

run: all
	@mkdir -p $(dir $(WAV))
	rm -f $(WAV) $(RESULTS)/tone.out $(RESULTS)/no_audio.out
	$(MAKE) -C $(ROOT) -s tone.test TESTS_DIR=$(TESTS_DIR) QEMU_AUDIO=wav,path=$(WAV) QEMU_TIMEOUT=20
	grep -qx pass $(RESULTS)/tone.result
	grep -q 'PROCESSOR SHUTDOWN' $(RESULTS)/tone.debug
	python3 validate_wav.py $(WAV)
	$(MAKE) -C $(ROOT) -s no_audio.test TESTS_DIR=$(TESTS_DIR) QEMU_AUDIO= QEMU_TIMEOUT=20
	grep -qx pass $(RESULTS)/no_audio.result
	grep -q 'PROCESSOR SHUTDOWN' $(RESULTS)/no_audio.debug

clean:
	rm -f $(INITS) $(WAV)
	rm -rf $(RESULTS)
