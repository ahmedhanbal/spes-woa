#!/usr/bin/env python3
"""Decode a UEFI log pulled from /sys/fs/pstore/console-ramoops-0 (see RamLogReplicate in uefi/SpesOtgDxe/Diag.c).

16 copies, 0x8000 apart: bitwise majority vote repairs DRAM bits lost during the reset.
Anything else (the test hung before the final copy step) is printed as it is.
"""
import sys

COPIES, STRIDE = 16, 0x8000

data = open(sys.argv[1], "rb").read() if len(sys.argv) > 1 else sys.stdin.buffer.read()
if len(data) >= COPIES * STRIDE:
    copies = [data[i * STRIDE:(i + 1) * STRIDE] for i in range(COPIES)]
    out = bytearray(STRIDE)
    for n, column in enumerate(zip(*copies)):
        for bit in range(8):
            if sum(c >> bit & 1 for c in column) > COPIES // 2:
                out[n] |= 1 << bit
    data = bytes(out).rstrip(b"\0")
else:
    sys.stderr.write("single copy (%d bytes): expect garbled characters\n" % len(data))
sys.stdout.buffer.write(data)
