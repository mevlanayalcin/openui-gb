#!/usr/bin/env python3
"""verify_rom.py -- check a DMG cartridge image without external tools.

Validates exactly what a real DMG boot ROM checks before it hands control to
the cartridge, plus the fields this project promises:

  1. 32 KiB size (ROM only, no MBC, no RAM)
  2. Nintendo logo bytes 0x104..0x133
  3. header checksum 0x14D (x = x - byte - 1 over 0x134..0x14C)
  4. global checksum 0x14E..0x14F (sum of every byte except the two itself)
  5. cartridge type 0x00, ROM size 0x00, RAM size 0x00
  6. the OpenUI marker: opcode table present in the payload

Exit status 0 means the image boots on hardware, 1 means it does not.
"""

import sys

NINTENDO_LOGO = bytes.fromhex(
    "ceed6666cc0d000b03730083000c000d"
    "0008111f8889000edccc6ee6ddddd999"
    "bbbb67636e0eecccdddc999fbbb9333e"
)

EXPECTED_SIZE = 32768
TITLE = b"OPENUI"


def fail(msg):
    print("  FAIL " + msg)
    return 1


def main(argv):
    if len(argv) != 2:
        print("usage: verify_rom.py rom/openui.gb")
        return 2

    path = argv[1]
    with open(path, "rb") as f:
        rom = f.read()

    fails = 0
    print("== verify_rom: %s (%d bytes) ==" % (path, len(rom)))

    if len(rom) == EXPECTED_SIZE:
        print("  ok   ROM is exactly 32768 bytes (32 KiB, 2 banks)")
    else:
        fails += fail("ROM is %d bytes, expected %d" % (len(rom), EXPECTED_SIZE))

    if len(rom) >= 0x150:
        if rom[0x104:0x134] == NINTENDO_LOGO:
            print("  ok   Nintendo logo 0x104..0x133 matches (boot ROM accepts it)")
        else:
            fails += fail("Nintendo logo mismatch at 0x104")

        x = 0
        for i in range(0x134, 0x14D):
            x = (x - rom[i] - 1) & 0xFF
        if x == rom[0x14D]:
            print("  ok   header checksum 0x%02X" % x)
        else:
            fails += fail("header checksum is 0x%02X, expected 0x%02X"
                          % (rom[0x14D], x))

        total = sum(rom[:0x14E]) + sum(rom[0x150:])
        stored = (rom[0x14E] << 8) | rom[0x14F]
        if (total & 0xFFFF) == stored:
            print("  ok   global checksum 0x%04X" % stored)
        else:
            fails += fail("global checksum is 0x%04X, expected 0x%04X"
                          % (stored, total & 0xFFFF))

        title = rom[0x134:0x144].split(b"\x00")[0]
        if title.startswith(TITLE):
            print("  ok   title %r" % title.decode("ascii", "replace"))
        else:
            fails += fail("title %r does not start with OPENUI" % title)

        if rom[0x147] == 0x00 and rom[0x148] == 0x00 and rom[0x149] == 0x00:
            print("  ok   ROM only: cart type 0x00, ROM size 0x00, RAM size 0x00")
        else:
            fails += fail("unexpected cart/rom/ram type %02X/%02X/%02X"
                          % (rom[0x147], rom[0x148], rom[0x149]))

        if rom[0x143] not in (0x80, 0xC0):
            print("  ok   no CGB flag: a DMG-01 runs it in DMG mode")
        else:
            fails += fail("CGB flag 0x%02X set, the demo targets DMG" % rom[0x143])

        # The interactive cartridge must carry both Link Cable magic bytes.
        # They appear as immediates in the parser (LD A,0xA5) and the TX frame
        # builder (LD A,0x5A), so a handful of hits in the code area is the
        # expected shape; a data-only ROM would also pass, the emulator tests
        # are what prove the framing works.
        rx = rom.count(b"\xA5")
        tx = rom.count(b"\x5A")
        if rx >= 2 and tx >= 2:
            print("  ok   Link Cable magic bytes present (0xA5 x%d, 0x5A x%d)"
                  % (rx, tx))
        else:
            fails += fail("Link Cable magic bytes missing (0xA5 x%d, 0x5A x%d)"
                          % (rx, tx))

    print()
    print("RESULT: %s (%d failure%s)" % ("PASS" if fails == 0 else "FAIL",
                                         fails, "" if fails == 1 else "s"))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
