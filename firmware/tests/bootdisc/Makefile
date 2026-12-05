# Firmware boot test disc (firmware/README.md, "Testing").
SH_PREFIX ?= sh-elf-
CC := $(SH_PREFIX)gcc
CFLAGS := -m2 -mb -O2 -ffreestanding -nostdlib -fno-builtin -Wall -Wextra

all: build/bootdisc.iso

build:
	mkdir -p $@

build/ip.bin: ip.S | build
	$(CC) $(CFLAGS) -c ip.S -o build/ip.o
	$(SH_PREFIX)objcopy -O binary build/ip.o $@

build/prog.bin: prog.c prog.S prog.ld | build
	$(CC) $(CFLAGS) -T prog.ld prog.S prog.c -lgcc -o build/prog.elf
	$(SH_PREFIX)objcopy -O binary build/prog.elf $@

build/bootdisc.iso: build/ip.bin build/prog.bin make_disc.py
	python3 make_disc.py build/ip.bin build/prog.bin $@

clean:
	rm -rf build
