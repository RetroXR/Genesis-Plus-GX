#!/usr/bin/env python3
"""Writes a 32 KiB Game Gear program for the gg-ext proof (gg_uart.scn).

It switches the EXT port's UART on at 4800 bps with the NMI on receive, then
sends a counting byte whenever the send buffer is empty. Its NMI handler reads
each byte the other console sends, which empties that console's send buffer.
C000 is the last byte sent, C001 the last received, C002 how many arrived.

    python3 make_uart_rom.py out.gg
"""
import sys

rom = bytearray(0x8000)

def put(addr, *data):
    rom[addr:addr + len(data)] = bytes(data)

# reset: di; ld sp,$DFF0; jp $0100
put(0x0000, 0xF3, 0x31, 0xF0, 0xDF, 0xC3, 0x00, 0x01)

# NMI: a byte arrived (bit 1 of $05), or the far end is missing
put(0x0066,
    0xF5,              # push af
    0xE5,              # push hl
    0xDB, 0x05,        # in a,($05)
    0xCB, 0x4F,        # bit 1,a
    0x28, 0x09,        # jr z,skip
    0xDB, 0x04,        # in a,($04)    takes the byte, the far end's buffer empties
    0x32, 0x01, 0xC0,  # ld ($C001),a
    0x21, 0x02, 0xC0,  # ld hl,$C002
    0x34,              # inc (hl)
    0xE1,              # skip: pop hl
    0xF1,              # pop af
    0xED, 0x45)        # retn

# main: UART on, 4800 bps, NMI on receive; send whenever the buffer is empty
put(0x0100,
    0x3E, 0x38,        # ld a,$38
    0xD3, 0x05,        # out ($05),a
    0xDB, 0x05,        # loop: in a,($05)
    0xCB, 0x47,        # bit 0,a
    0x20, 0xFA,        # jr nz,loop
    0x3A, 0x00, 0xC0,  # ld a,($C000)
    0x3C,              # inc a
    0x32, 0x00, 0xC0,  # ld ($C000),a
    0xD3, 0x03,        # out ($03),a
    0x18, 0xEF)        # jr loop

# header: Game Gear, export, 32 KiB
put(0x7FF0, *b"TMR SEGA")
rom[0x7FFF] = 0x7C

with open(sys.argv[1], "wb") as f:
    f.write(rom)
