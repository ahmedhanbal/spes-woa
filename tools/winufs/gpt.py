#!/usr/bin/env python3
"""Partition table of sda (4096-byte sectors) for Windows on the phone's own storage. Works on files only.

  gpt.py add <primary> <backup> <f2fs superblock> <out folder>
      userdata ends exactly where its (already shrunk) F2FS ends, esp and win fill the rest. Android runs resize.f2fs at
      every start, so a larger partition would be filled again: shrink and write this table without starting Android between.
  gpt.py image <primary> <backup> <out folder>
      the same table with esp as a basic data partition, for build-ufs.ps1 (Windows gives an ESP no drive letter)
Files: primary = the first 6 sectors of sda, backup = the last 5, superblock = the first 2 sectors of the decrypted userdata.
"""
import os
import struct
import sys
import uuid
import zlib

BS, ESP, BASIC = 4096, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"


def load(primary, backup):
    p, b = (bytearray(open(f, "rb").read()) for f in (primary, backup))
    assert (len(p), len(b)) == (6 * BS, 5 * BS)
    for buf, at in ((p, BS), (b, 4 * BS)):
        h = bytearray(buf[at:at + 92])
        crc, = struct.unpack_from("<I", h, 16)
        struct.pack_into("<I", h, 16, 0)
        assert h[:8] == b"EFI PART" and zlib.crc32(h) == crc and struct.unpack_from("<2I", h, 80) == (32, 128)
        assert struct.unpack_from("<I", h, 88)[0] == zlib.crc32(p[2 * BS:3 * BS])
    assert p[2 * BS:3 * BS] == b[:BS]
    return p, b, p[2 * BS:3 * BS]


def save(p, b, e, out):
    p[2 * BS:3 * BS] = b[:BS] = e
    for buf, at in ((p, BS), (b, 4 * BS)):
        struct.pack_into("<I", buf, at + 88, zlib.crc32(e))
        struct.pack_into("<I", buf, at + 16, 0)
        struct.pack_into("<I", buf, at + 16, zlib.crc32(buf[at:at + 92]))
    os.makedirs(out, exist_ok=True)
    for name, buf in (("primary.bin", p), ("backup.bin", b)):
        open(os.path.join(out, name), "wb").write(buf)


def find(e, name):
    at = [i for i in range(0, BS, 128) if e[i + 56:i + 128].decode("utf-16-le").rstrip("\0") == name]
    assert len(at) == 1, "%d partitions named %s" % (len(at), name)
    return at[0]


def add(primary, backup, superblock, out):
    p, b, e = load(primary, backup)
    sb = open(superblock, "rb").read()
    blocks = {struct.unpack_from("<Q", sb, o + 36)[0] for o in (1024, 5120)}
    assert len(blocks) == 1 and sb[1024:1028] == sb[5120:5124] == bytes.fromhex("1020f5f2")
    last = struct.unpack_from("<Q", p, BS + 48)[0]
    u = find(e, "userdata")
    start, end = struct.unpack_from("<2Q", e, u + 32)
    assert end == last, "userdata is not the last partition"
    end = start + blocks.pop() - 1
    assert end < last
    struct.pack_into("<Q", e, u + 40, end)
    esp = (end + 256) // 256 * 256
    win = esp + 300 * 256
    for i, kind, a, z, name in ((u + 128, ESP, esp, win - 1, "esp"), (u + 256, BASIC, win, (last + 1) // 256 * 256 - 1, "win")):
        assert not any(e[i:i + 128])
        struct.pack_into("<16s16s2Q", e, i, uuid.UUID(kind).bytes_le, uuid.uuid4().bytes_le, a, z)
        n = name.encode("utf-16-le")
        e[i + 56:i + 56 + len(n)] = n
        print(name, a, z)
    save(p, b, e, out)


def image(primary, backup, out):
    p, b, e = load(primary, backup)
    i = find(e, "esp")
    e[i:i + 16] = uuid.UUID(BASIC).bytes_le
    save(p, b, e, out)


{"add": add, "image": image}[sys.argv[1]](*sys.argv[2:])
