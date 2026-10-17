#!/usr/bin/env python3
"""Shows what a KH:COM save (the GBA's 64 KiB SRAM, ux0:data/khcom/khcom*.sav)
holds: the header's flags and file summaries, and whether each of the game's
blocks is valid (signature and checksum, src/save.c): the quick save
("system"), Sora's two files and Riku's two files.

    python3 tools/vita/inspect_save.py khcom3.sav
"""
import struct
import sys

HEADER, HEADER_SIZE = 0x10, 0x40
SYSTEM, SYSTEM_SIZE = 0x90, 0xF14
SMALL, SMALL_SIZE = 0x1EC0, 0x418
LARGE, LARGE_SIZE = 0x2F20, 0xF14
SIGNATURES = (b"KHCOM_BACKUP_VER00000012", b"KHCOM_BACKUP_VER00000013")  # USA, Europe


def status(sram, off, size):
    block = sram[off:off + size]
    if block[:24] not in SIGNATURES:
        return "empty"
    words = struct.unpack_from("<%dH" % (size // 2), block)
    s = sum(words)
    s = (s & 0xFFFF) + (s >> 16)
    return "ok" if (~(s + (s >> 16))) & 0xFFFF == 0 else "BAD CHECKSUM"


def common(sram, off):
    flags, = struct.unpack_from("<I", sram, off + 0x1C)
    floor, world = sram[off + 0x1C + 0x90], sram[off + 0x1C + 0x91]
    play, = struct.unpack_from("<I", sram, off + 0x1C + 0x94)
    return "flags %04X floor %d world %d time %d:%02d" % (flags, floor, world, play // 3600, play // 60 % 60)


def main():
    sram = open(sys.argv[1], "rb").read()
    for slot in range(2):
        off = HEADER + slot * HEADER_SIZE
        print("header copy %d: %s" % (slot, status(sram, off, HEADER_SIZE)))
    flags, lang = struct.unpack_from("<HH", sram, HEADER + 0x1C)
    names = [n for bit, n in ((1, "sora-clear"), (2, "riku-title"), (4, "riku-clear")) if flags & bit]
    print("header flags %X (%s), language %d" % (flags, ", ".join(names) or "none", lang))
    for i, who in enumerate(("Sora 1", "Sora 2", "Riku 1", "Riku 2")):
        floor, world, level, _, play = struct.unpack_from("<BBBBI", sram, HEADER + 0x20 + i * 8)
        print("  summary %s: floor %d world %d level %d time %d:%02d" % (who, floor, world, level,
                                                                         play // 3600, play // 60 % 60))
    blocks = [("quick save", SYSTEM, SYSTEM_SIZE, 0)] + \
             [("Sora %d" % (f + 1), LARGE + f * LARGE_SIZE * 2, LARGE_SIZE, 0) for f in range(2)] + \
             [("Riku %d" % (f + 1), SMALL + f * SMALL_SIZE * 2, SMALL_SIZE, 0) for f in range(2)]
    for name, base, size, _ in blocks:
        for copy in range(2):
            off = base + copy * size
            st = status(sram, off, size)
            print("%-10s copy %d: %-12s %s" % (name, copy, st, common(sram, off) if st != "empty" else ""))


if __name__ == "__main__":
    main()
