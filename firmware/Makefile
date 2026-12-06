# Titan's clean-room Saturn firmware (README.md).
#
# Needs a big-endian SH-2 C compiler (sh-elf-gcc built with
# --with-multilib-list=m2 --with-endian=big) and SH binutils (sh-elf-*).
# Set SH_CC / SH_PREFIX if yours are named differently.

SH_PREFIX ?= sh-elf-
SH_CC     ?= $(SH_PREFIX)gcc
OBJCOPY   ?= $(SH_PREFIX)objcopy
PYTHON    ?= python3

BUILD := build
CFLAGS := -m2 -mb -O2 -std=c11 -ffreestanding -fno-builtin -nostdlib -fno-pic \
          -ffunction-sections -fdata-sections -Wall -Wextra -Werror -Isrc
LDFLAGS := -m2 -mb -nostdlib -T link.ld -Wl,--gc-sections

SRCS := src/start.S src/main.c src/services.c src/cd.c src/screen.c src/font.c \
        src/debug.c src/lib.c src/bup.c
OBJS := $(patsubst src/%,$(BUILD)/%.o,$(SRCS))

all: $(BUILD)/titan-ipl.bin

src/font.c: tools/make_font.py
	$(PYTHON) tools/make_font.py $@

$(BUILD)/%.c.o: src/%.c src/*.h | $(BUILD)
	$(SH_CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.S.o: src/%.S | $(BUILD)
	$(SH_CC) $(CFLAGS) -c $< -o $@

$(BUILD)/titan-ipl.elf: $(OBJS) link.ld
	$(SH_CC) $(LDFLAGS) $(OBJS) -lgcc -o $@

# The IPL is always 512 KiB; unused space is 0xFF.
$(BUILD)/titan-ipl.bin: $(BUILD)/titan-ipl.elf
	$(OBJCOPY) -O binary --gap-fill 0xFF $< $@.tmp
	$(PYTHON) -c "import sys; d=open('$@.tmp','rb').read(); \
assert len(d) <= 524288, 'firmware is larger than 512 KiB'; \
open('$@','wb').write(d + b'\xff' * (524288 - len(d)))"
	rm -f $@.tmp

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: all clean
