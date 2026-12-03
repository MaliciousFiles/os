# Opt-in kernel tests. Invoke from the repository root, never from kernel/.
.DEFAULT_GOAL := all
SHELL := /bin/sh

BUILD := build/playback-state-tests
TEST_MAKEFILE := tests/audio/Makefile
TOOLS_DIR ?= $(firstword $(wildcard /u/gheith/public/tools26/bin))
ifneq ($(TOOLS_DIR),)
CC := $(TOOLS_DIR)/gcc
CXX := $(TOOLS_DIR)/g++
else
CC := gcc-14
CXX := g++-14
endif
HOST_CC ?= cc
PYTHON ?= python3
UTCS_OPTS ?= -O3
QEMU_SMP ?= 1 4
QEMU_TIMEOUT ?= 45

SOURCES := $(shell find kernel -type f \( -name '*.c' -o -name '*.cc' -o -name '*.S' \) | sort)
SOURCES := $(filter-out kernel/kernel_main.cc,$(SOURCES))
OBJECTS := $(addprefix $(BUILD)/,$(addsuffix .o,$(SOURCES)))
TEST_OBJECT := $(BUILD)/tests/audio/playback_state_test.cc.o
CFLAGS := $(UTCS_OPTS) -std=gnu18 -Wall -Werror @common.flags
CXXFLAGS := $(UTCS_OPTS) -std=gnu++23 -Wall -Werror @common.flags
LIMINE_FILES := limine.conf limine/limine-bios.sys limine/BOOTX64.EFI

.PHONY: all run check_compiler
all: $(BUILD)/boot.img

check_compiler:
	@test "$(firstword $(subst ., ,$(shell $(CXX) -dumpfullversion)))" = 14 || { echo 'These kernel tests require GCC 14.' >&2; exit 1; }

$(BUILD)/%.cc.o: %.cc $(TEST_MAKEFILE) common.flags | check_compiler
	@mkdir -p $(dir $@)
	$(CXX) -I$(CURDIR) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.c.o: %.c $(TEST_MAKEFILE) common.flags | check_compiler
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.S.o: %.S $(TEST_MAKEFILE) common.flags | check_compiler
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/kernel.elf: $(OBJECTS) $(TEST_OBJECT) script.ld common.flags $(TEST_MAKEFILE)
	$(CXX) @common.flags -nostdlib -static -T script.ld $(OBJECTS) $(TEST_OBJECT) -o $@

# Keep even the bootloader installer out of the source tree.
$(BUILD)/limine: limine/limine.c $(wildcard limine/*.h) $(TEST_MAKEFILE)
	@mkdir -p $(BUILD)
	$(HOST_CC) -O2 -std=c99 -Ilimine limine/limine.c -o $@

$(BUILD)/boot.img: $(BUILD)/kernel.elf $(BUILD)/limine $(LIMINE_FILES) $(TEST_MAKEFILE)
	rm -f $@
	truncate -s 20M $@
	PATH="$$PATH:/usr/sbin:/sbin" sgdisk $@ -n 1:2048 -t 1:ef00 -m 1 > $(BUILD)/image.log 2>&1
	$(BUILD)/limine bios-install $@ >> $(BUILD)/image.log 2>&1
	mformat -i $@@@1M >> $(BUILD)/image.log 2>&1
	mmd -i $@@@1M ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine >> $(BUILD)/image.log 2>&1
	mcopy -i $@@@1M $(BUILD)/kernel.elf ::/boot/kernel >> $(BUILD)/image.log 2>&1
	mcopy -i $@@@1M $(LIMINE_FILES) ::/boot/limine >> $(BUILD)/image.log 2>&1

run: all
	$(PYTHON) tests/audio/run.py --smp $(QEMU_SMP) --timeout $(QEMU_TIMEOUT)

-include $(OBJECTS:.o=.d) $(TEST_OBJECT:.o=.d)
