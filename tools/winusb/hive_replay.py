#!/usr/bin/env python3
"""Replay the transaction logs of an offline registry hive (Windows 8.1+ log format) into a clean copy.

  hive_replay.py <hive> <hive.LOG1> <hive.LOG2> <output>

For a Windows drive that was not shut down completely, when "reg load" is not possible. Format: regf specification by
Maxim Suhanov. Every entry is checked with its Marvin32 hashes; the first bad or out-of-sequence entry ends the replay.
"""
import struct
import sys

M32 = 0xFFFFFFFF


def rol(v, n):
    return ((v << n) | (v >> (32 - n))) & M32


def marvin(data, seed=0x82EF4D887A4E55C5):
    lo, hi = seed & M32, seed >> 32

    def mix(lo, hi, v):
        lo = (lo + v) & M32
        hi ^= lo
        lo = (rol(lo, 20) + hi) & M32
        hi = rol(hi, 9) ^ lo
        lo = (rol(lo, 27) + hi) & M32
        return lo, rol(hi, 19)

    end = len(data) & ~3
    for (v,) in struct.iter_unpack("<I", data[:end]):
        lo, hi = mix(lo, hi, v)
    lo, hi = mix(lo, hi, int.from_bytes(data[end:] + b"\x80", "little"))
    lo, hi = mix(lo, hi, 0)
    return lo | hi << 32


def checksum(block):
    x = 0
    for (v,) in struct.iter_unpack("<I", block[:508]):
        x ^= v
    return {0: 1, M32: M32 - 1}.get(x, x)


def entries(log):
    if log[:4] != b"regf" or checksum(log) != struct.unpack_from("<I", log, 508)[0]:
        return
    at, expect = 512, None
    while log[at:at + 4] == b"HvLE":
        size, _flags, seq, bins, count = struct.unpack_from("<5I", log, at + 4)
        h1, h2 = struct.unpack_from("<2Q", log, at + 24)
        e = log[at:at + size]
        if len(e) != size or size < 512 or marvin(e[:32]) != h2 or marvin(e[40:]) != h1 or expect not in (None, seq):
            break
        pages, pos = [], 40 + 8 * count
        for i in range(count):
            off, n = struct.unpack_from("<2I", e, 40 + 8 * i)
            pages.append((off, e[pos:pos + n]))
            pos += n
        yield seq, bins, pages
        at, expect = at + size, (seq + 1) & M32


def main():
    hive = bytearray(open(sys.argv[1], "rb").read())
    assert hive[:4] == b"regf" and checksum(hive) == struct.unpack_from("<I", hive, 508)[0], "damaged base block"
    seq1, seq2 = struct.unpack_from("<2I", hive, 4)
    print("hive: sequence %d / %d (%s)" % (seq1, seq2, "clean" if seq1 == seq2 else "needs its logs"))
    logs = [list(entries(open(p, "rb").read())) for p in sys.argv[2:4]]
    for p, l in zip(sys.argv[2:4], logs):
        print("%s: %d valid entries%s" % (p.replace("\\", "/").split("/")[-1], len(l), ", sequence %d..%d" % (l[0][0], l[-1][0]) if l else ""))
    want, done = seq2, 0
    for log in sorted((l for l in logs if l), key=lambda l: l[0][0]):
        for seq, bins, pages in log:
            if seq < want:
                continue
            if seq != want and done:
                break
            if seq not in (want, seq1) and not done:      # loading a hive already raises its first number
                sys.exit("gap: the hive is at %d / %d, the logs start at %d" % (seq1, seq2, seq))
            if len(hive) < 4096 + bins:
                hive.extend(bytes(4096 + bins - len(hive)))
            for off, data in pages:
                hive[4096 + off:4096 + off + len(data)] = data
            struct.pack_into("<I", hive, 40, bins)
            want, done = seq + 1, done + 1
    if seq1 != seq2 and not done:
        sys.exit("no usable log entries")
    struct.pack_into("<2I", hive, 4, want, want)
    struct.pack_into("<I", hive, 508, checksum(hive))
    open(sys.argv[4], "wb").write(hive)
    print("applied %d entries, sequence is now %d, %d bytes" % (done, want, len(hive)))


main()
