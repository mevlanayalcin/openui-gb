# BURN THE CARTRIDGE -- OpenUI Lang 1.0 on a DMG-01
#
#   make            ROM + host boot test
#   make check      ROM header verification + peanut_gb boot test
#   make e2e        headless end-to-end emulator test, PNG screenshots, report
#   make wasm       Emscripten web console into web-dist/ (needs Docker)
#   make clean
#
# The ROM needs GBDK-2020 (lcc).  Point GBDK_HOME at it, or leave the default
# and keep the toolchain at ../tools/gbdk.

GBDK_HOME ?= ../tools/gbdk
CC        ?= cc
PYTHON    ?= python3
CFLAGS    ?= -O2 -std=c99 -Wall -Wextra
LDFLAGS   ?=

ROM       := rom/openui.gb
BOOT      := tools/boot_test
E2E       := tests/gb_e2e_test
ARTIFACTS ?= ../artifacts

INCLUDES  := -Irom/include -Irom/src -Ithird_party/peanut_gb -Ibridge
BRIDGE    := bridge/openui_gb_compiler.c bridge/openui_gb_compiler.h
ROMSRC    := rom/src/main.c rom/src/tiles.c rom/src/audio.c \
             rom/src/tiles.h rom/src/audio.h rom/include/protocol.h

.PHONY: all rom rom-check boot-test check e2e wasm clean help

all: rom $(BOOT)

help:
	@sed -n '2,9p' Makefile

# ---------------------------------------------------------------- cartridge

rom: $(ROM)

$(ROM): $(ROMSRC)
	$(MAKE) -C rom GBDK_HOME=$(abspath $(GBDK_HOME))

rom-check: $(ROM)
	$(PYTHON) tools/verify_rom.py $(ROM)

# ------------------------------------------------------------- host tests

$(BOOT): tools/boot_test.c $(ROM) $(ROMSRC)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ tools/boot_test.c $(LDFLAGS)

boot-test: $(BOOT)

check: rom-check $(BOOT)
	./$(BOOT) $(ROM)

$(E2E): tests/gb_e2e_test.c $(BRIDGE) $(ROM)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ tests/gb_e2e_test.c \
		bridge/openui_gb_compiler.c $(LDFLAGS)

e2e: $(E2E) $(ROM)
	./$(E2E) $(ROM) $(ARTIFACTS)

# ------------------------------------------------------------ web console

wasm:
	sh web/build_wasm.sh .

# ------------------------------------------------------------------- clean

clean:
	$(MAKE) -C rom clean
	rm -f $(BOOT) $(E2E)
	rm -rf build-wasm
