# Checked-in binaries, built separately from kernel

CC = gcc
# Disable loop recognition to prevent memcpy recursion
CFLAGS = -O2 -Wall -Werror -ffreestanding -fno-pie -fno-stack-protector \
         -fcf-protection=none -fno-asynchronous-unwind-tables \
         -fno-tree-loop-distribute-patterns -Ilibc/include -Itesting
LDFLAGS = -static -nostdlib -no-pie -s -Wl,--build-id=none \
          -Wl,-z,noexecstack -Wl,-z,noseparate-code

LIBC = $(wildcard libc/*.c libc/*.S)
TESTING = $(wildcard testing/*.S)
HEADERS = $(wildcard libc/include/*.h libc/include/*/*.h testing/*.h)

# Other suites can be selected with TESTS_DIR=../tests/demos (or input).
# Audio has its own Makefiles under tests/audio/.
TESTS_DIR ?= ../tests/regression
INITS = $(patsubst %/src,%/sbin/init,$(wildcard $(TESTS_DIR)/*.dir/src))

all: $(INITS)

.SECONDEXPANSION:
../%/sbin/init: $$(wildcard ../$$*/src/*.c ../$$*/src/*.cc) $(LIBC) $(TESTING) $(HEADERS) \
                Makefile
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(wildcard ../$*/src/*.c ../$*/src/*.cc) $(LIBC) \
	      $(TESTING)

clean:
	rm -f $(INITS)

.PHONY: all clean
