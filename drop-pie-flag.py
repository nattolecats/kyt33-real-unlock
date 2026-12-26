#!/usr/bin/env python3
"""Clears DF_1_PIE in a 64-bit Android program, used by the Makefile.

The linker of a current NDK sets this flag. The linker of Android 7.x does not
know it and prints "unsupported flags DT_FLAGS_1=0x8000001" at every start.
"""
import struct
import sys

PT_DYNAMIC = 2
DT_NULL = 0
DT_FLAGS_1 = 0x6FFFFFFB
DF_1_PIE = 0x08000000

path = sys.argv[1]
with open(path, "rb") as f:
    elf = bytearray(f.read())
if elf[:5] != b"\x7fELF\x02":
    sys.exit(path + ": not a 64-bit ELF file")

(phoff,) = struct.unpack_from("<Q", elf, 32)
phentsize, phnum = struct.unpack_from("<HH", elf, 54)
for header in range(phoff, phoff + phnum * phentsize, phentsize):
    if struct.unpack_from("<I", elf, header)[0] != PT_DYNAMIC:
        continue
    (start,) = struct.unpack_from("<Q", elf, header + 8)
    (size,) = struct.unpack_from("<Q", elf, header + 32)
    for entry in range(start, start + size, 16):
        tag, value = struct.unpack_from("<QQ", elf, entry)
        if tag == DT_NULL:
            break
        if tag == DT_FLAGS_1:
            struct.pack_into("<Q", elf, entry + 8, value & ~DF_1_PIE)

with open(path, "wb") as f:
    f.write(elf)
