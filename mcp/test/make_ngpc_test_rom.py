#!/usr/bin/env python3
"""Generate a minimal clean-room Neo Geo Pocket Color test BIOS and ROM.

The synthetic BIOS maps CS0 to 0x200000 (MSAR0/MAMR0/B0CS) and jumps into the
cartridge ROM at 0x200000. The cartridge disables IRQs, selects background
color 0 in K2GE, writes bright green (RGB444 0x00F0) to background palette
entry 0 (0x83E0), and loops forever.

Usage:
    make_ngpc_test_rom.py <output-bios.rom> <output.ngpc>
"""

import struct
import sys


def build_ngpc_bios() -> bytes:
    bios = bytearray(0x10000)

    # Boot entry at 0xFF0000 (BIOS offset 0x0000)
    code = bytearray([
        # DI (EI 7)
        0x06, 0x07,
        # LD.B (0x3C), 0x20  -> MSAR0: CS0 base address = 0x200000
        0x08, 0x3C, 0x20,
        # LD.B (0x3D), 0xFF  -> MAMR0: CS0 mask = 2 MiB window
        0x08, 0x3D, 0xFF,
        # LD.B (0x68), 0x10  -> B0CS: enable CS0, 16-bit bus
        0x08, 0x68, 0x10,
        # JP 0x200000 (24-bit absolute)
        0x1B, 0x00, 0x00, 0x20,
    ])
    bios[0x0000:0x0000 + len(code)] = code

    # Hardware reset vector at 0xFFFF00 (BIOS offset 0xFF00) -> 0xFF0000
    bios[0xFF00:0xFF03] = bytes([0x00, 0x00, 0xFF])
    return bytes(bios)


def build_ngpc_rom() -> bytes:
    rom = bytearray(0x80000)  # 4 Mbit flash (minimum standard size)

    # Entry at 0x200000 (ROM offset 0x0000): jump past header to 0x200040
    rom[0x0000:0x0004] = bytes([0x1B, 0x40, 0x00, 0x20])

    # Cartridge label at 0x24..0x2F (read by mia)
    rom[0x24:0x30] = b'TEST NGPC   '

    # Program at 0x200040 (ROM offset 0x0040)
    code = bytearray([
        # DI (EI 7)
        0x06, 0x07,
        # LD.B (0x8000), 0x00  -> disable HBlank/VBlank IRQs
        0xF1, 0x00, 0x80, 0x00, 0x00,
        # LD.B (0x8004), 0xA0  -> window.hlength = 160
        0xF1, 0x04, 0x80, 0x00, 0xA0,
        # LD.B (0x8005), 0x98  -> window.vlength = 152
        0xF1, 0x05, 0x80, 0x00, 0x98,
        # LD.B (0x8118), 0x00  -> background mode 0, color index 0
        0xF1, 0x18, 0x81, 0x00, 0x00,
        # LD.W (0x83E0), 0x00F0  -> K2GE bg palette 0 (RGB444: r=0, g=15, b=0)
        0xF1, 0xE0, 0x83, 0x02, 0xF0, 0x00,
        # JR T, -2 (loop forever)
        0x68, 0xFE,
    ])
    rom[0x0040:0x0040 + len(code)] = code
    return bytes(rom)


def main():
    if len(sys.argv) != 3:
        print(f'usage: {sys.argv[0]} <output-bios.rom> <output.ngpc>', file=sys.stderr)
        sys.exit(2)
    bios = build_ngpc_bios()
    rom = build_ngpc_rom()
    with open(sys.argv[1], 'wb') as f:
        f.write(bios)
    with open(sys.argv[2], 'wb') as f:
        f.write(rom)
    print(f'wrote {len(bios)} bytes to {sys.argv[1]} and {len(rom)} bytes to {sys.argv[2]}')


if __name__ == '__main__':
    main()
