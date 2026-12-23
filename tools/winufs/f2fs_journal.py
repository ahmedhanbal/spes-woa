#!/usr/bin/env python3
"""Leftover SIT journal entries after an F2FS shrink. Works on files only.

The kernel's shrink can leave empty entries for segments behind the new end. The file system then does not mount any more
("Wrong journal entry on segno", error -117) and Android may offer a factory reset. Measured on spes, 2026-12-13.

  f2fs_journal.py where <first 2 blocks>              prints first block and number of blocks of the checkpoint area
  f2fs_journal.py fix <first 2 blocks> <checkpoint area> <output block>
      prints "clean", or writes the repaired block to <output block> and prints "fix <block number>"
Blocks are 4096 bytes of the decrypted, unmounted userdata.
"""
import struct
import sys

BS, SIT, SIZE = 4096, 507, 78            # compacted summary: NAT journal, then at 507 the SIT journal with 78-byte entries


def main():
    head = open(sys.argv[2], "rb").read()
    assert len(head) == 2 * BS and head[1024:1028] == bytes.fromhex("1020f5f2"), "no F2FS superblock"
    sb = head[1024:]
    segments, cp = (struct.unpack_from("<I", sb, o)[0] for o in (68, 76))
    if sys.argv[1] == "where":
        print(cp, 1024)
        return
    area = open(sys.argv[3], "rb").read()
    assert len(area) == 1024 * BS
    best = None
    for p in (0, 512):
        b = area[p * BS:(p + 1) * BS]
        version, = struct.unpack_from("<Q", b, 0)
        flags, blocks, start = struct.unpack_from("<3I", b, 132)
        if not 2 <= blocks <= 512 or start >= blocks:
            continue
        if struct.unpack_from("<Q", area, (p + blocks - 1) * BS)[0] == version and (best is None or version > best[0]):
            best = version, p + start, flags
    assert best, "no valid checkpoint"
    _, at, flags = best
    assert flags & 4, "summary is not compacted, cannot check it"
    b = bytearray(area[at * BS:(at + 1) * BS])
    count, = struct.unpack_from("<H", b, SIT)
    assert count <= 6, "unexpected journal"
    good = []
    for i in range(count):
        e = bytes(b[SIT + 2 + i * SIZE:SIT + 2 + (i + 1) * SIZE])
        segment, valid = struct.unpack_from("<IH", e)
        if segment < segments:
            good.append(e)
        else:
            assert valid & 0x3FF == 0 and not any(e[6:70]), "segment %d behind the end is not empty" % segment
    if len(good) == count:
        print("clean")
        return
    struct.pack_into("<H", b, SIT, len(good))
    b[SIT + 2:SIT + 2 + len(good) * SIZE] = b"".join(good)
    open(sys.argv[4], "wb").write(b)
    print("fix", cp + at)


main()
