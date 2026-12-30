#!/usr/bin/env python3
"""Generate a minimal clean-room Sega Mega Drive test ROM.

The ROM boots on 68000, handles TMSS if enabled, configures the VDP for
320x224 Mode 5 display, sets CRAM color 0 (backdrop) to bright green (BGR333
0x00E0), and loops forever.

Usage:
    make_md_test_rom.py <output.md>
"""

import struct
import sys


def build_md_rom() -> bytes:
    rom = bytearray(0x1000)

    # 68000 vector table: initial SSP = 0x00FFFE00, reset PC = 0x00000200
    struct.pack_into('>I', rom, 0x00, 0x00FFFE00)
    for vec in range(1, 64):
        struct.pack_into('>I', rom, vec * 4, 0x00000200)

    # Standard Mega Drive ROM header at 0x100..0x1FF
    def put_ascii(off: int, text: str, width: int):
        b = text.encode('ascii')[:width].ljust(width, b' ')
        rom[off:off + width] = b

    put_ascii(0x100, 'SEGA MEGA DRIVE ', 16)
    put_ascii(0x110, '(C)ARES 2026    ', 16)
    put_ascii(0x120, 'ARES MCP TEST ROM', 48)
    put_ascii(0x150, 'ARES MCP TEST ROM', 48)
    put_ascii(0x180, 'GM 00000001-00', 14)
    struct.pack_into('>H', rom, 0x18E, 0x0000)  # checksum (unused by ares)
    put_ascii(0x190, 'J6', 16)
    struct.pack_into('>II', rom, 0x1A0, 0x00000000, len(rom) - 1)
    struct.pack_into('>II', rom, 0x1A8, 0x00FF0000, 0x00FFFFFF)
    put_ascii(0x1B0, '', 12)  # no SRAM
    put_ascii(0x1F0, 'JUE', 16)

    # 68000 program at 0x200
    code = bytearray([
        # move.b 0xA10001.l, d0
        0x10, 0x39, 0x00, 0xA1, 0x00, 0x01,
        # andi.b #0x0F, d0
        0x02, 0x00, 0x00, 0x0F,
        # beq.s +10 (skip TMSS write when version == 0)
        0x67, 0x0A,
        # move.l #'SEGA', 0xA14000.l
        0x23, 0xFC, 0x53, 0x45, 0x47, 0x41, 0x00, 0xA1, 0x40, 0x00,
        # lea 0xC00004.l, a0 (VDP control port)
        0x41, 0xF9, 0x00, 0xC0, 0x00, 0x04,
        # lea 0xC00000.l, a1 (VDP data port)
        0x43, 0xF9, 0x00, 0xC0, 0x00, 0x00,
        # move.w #0x8004, (a0)  reg 0: Mode 5
        0x30, 0xBC, 0x80, 0x04,
        # move.w #0x8144, (a0)  reg 1: Display Enable, Mode 5
        0x30, 0xBC, 0x81, 0x44,
        # move.w #0x8700, (a0)  reg 7: Background color palette 0, index 0
        0x30, 0xBC, 0x87, 0x00,
        # move.w #0x8C81, (a0)  reg 12: H40 (320px wide)
        0x30, 0xBC, 0x8C, 0x81,
        # move.w #0x8F02, (a0)  reg 15: Auto-increment 2
        0x30, 0xBC, 0x8F, 0x02,
        # move.l #0xC0000000, (a0)  CRAM write address 0
        0x20, 0xBC, 0xC0, 0x00, 0x00, 0x00,
        # move.w #0x00E0, (a1)  BGR333 bright green
        0x32, 0xBC, 0x00, 0xE0,
        # bra.s -2 (halt loop)
        0x60, 0xFE,
    ])
    rom[0x200:0x200 + len(code)] = code
    return bytes(rom)


def main():
    if len(sys.argv) != 2:
        print(f'usage: {sys.argv[0]} <output.md>', file=sys.stderr)
        sys.exit(2)
    data = build_md_rom()
    with open(sys.argv[1], 'wb') as f:
        f.write(data)
    print(f'wrote {len(data)} bytes to {sys.argv[1]}')


if __name__ == '__main__':
    main()
