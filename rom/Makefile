# BURN THE CARTRIDGE -- 32 KiB DMG-01 ROM
#
#   make          build rom/openui.gb
#   make check    size / logo / header / global checksum verification
#   make emu      boot the ROM in the peanut_gb reference emulator (180 frames)
#   make clean

GBDK_HOME ?= ../../tools/gbdk
LCC       ?= $(GBDK_HOME)/bin/lcc
PYTHON    ?= python3
CC        ?= cc

PROJECT   := openui
TARGET    := $(PROJECT).gb

SRC       := src/main.c src/tiles.c src/audio.c
HDR       := src/tiles.h src/audio.h include/protocol.h
OBJ       := $(SRC:.c=.o)

# DMG-01, ROM only, 2 banks = 32 KiB, no CGB flag, map file for the emulator.
CFLAGS    := -Iinclude -Isrc
WARN      := -Wf--Werror
LCCFLAGS  := $(CFLAGS) -Wm-yt0x00 -Wm-ynOPENUI -Wl-m $(WARN)

all: $(TARGET)

$(TARGET): $(SRC) $(HDR)
	$(LCC) $(LCCFLAGS) -o $@ $(SRC)

check: $(TARGET)
	$(PYTHON) ../tools/verify_rom.py $(TARGET)

emu: $(TARGET) ../tools/boot_test.c $(HDR)
	$(CC) -O2 -std=c99 -Wall -Wextra -Werror \
		-I../third_party/peanut_gb -Iinclude -Isrc \
		-o ../tools/boot_test ../tools/boot_test.c
	../tools/boot_test $(TARGET)

clean:
	rm -f $(TARGET) *.o *.lst *.map *.ihx *.sym *.cdb *.adb *.asm *.noi *.rst

.PHONY: all check emu clean
