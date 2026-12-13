#!/usr/bin/env python3
"""Offline edits for the test Windows PE (python3-hivex).

  hive.py bcd <BCD>        verbose boot, test signing on, stay on the crash screen
  hive.py system <SYSTEM>  partmgr SanPolicy = 4: keep internal disks offline, so Android's storage is never written
  hive.py trust <SOFTWARE> <cert.cer>
                           add a test-signing certificate to Root and TrustedPublisher (PE has no certutil)
"""
import hashlib
import struct
import sys

import hivex

REG_BINARY, REG_DWORD = 3, 4
OSLOADER = 0x10200003                    # BCD object type: Windows boot loader
BOOLEANS = {
    "16000049": 1,                       # testsigning
    "26000024": 1,                       # nocrashautoreboot
    "26000091": 1,                       # sos
    "16000009": 0,                       # recoveryenabled
}


def child(h, node, name):
    return h.node_get_child(node, name) or h.node_add_child(node, name)


def bcd(h):
    done = 0
    for obj in h.node_children(h.node_get_child(h.root(), "Objects")):
        desc = h.node_get_child(obj, "Description")
        kind = struct.unpack("<I", h.value_value(h.node_get_value(desc, "Type"))[1][:4])[0]
        if kind != OSLOADER:
            continue
        elements = h.node_get_child(obj, "Elements")
        for name, on in BOOLEANS.items():
            h.node_set_value(child(h, elements, name), {"key": "Element", "t": REG_BINARY, "value": bytes([on])})
        done += 1
    assert done == 1, "expected one OS loader entry, found %d" % done


def system(h):
    node = h.root()
    for part in ("ControlSet001", "Services", "partmgr", "Parameters"):
        node = child(h, node, part)
    h.node_set_value(node, {"key": "SanPolicy", "t": REG_DWORD, "value": struct.pack("<I", 4)})


def trust(h):
    der = open(sys.argv[3], "rb").read()
    assert der[0] == 0x30, "certificate must be DER"
    sha1 = hashlib.sha1(der).digest()
    # serialized certificate: {property id, 1, length, data}; 3 = SHA-1 hash, 32 = the certificate
    blob = b"".join(struct.pack("<III", i, 1, len(d)) + d for i, d in ((3, sha1), (32, der)))
    for store in ("ROOT", "TrustedPublisher"):
        node = h.root()
        for part in ("Microsoft", "SystemCertificates", store, "Certificates", sha1.hex().upper()):
            node = child(h, node, part)
        h.node_set_value(node, {"key": "Blob", "t": REG_BINARY, "value": blob})


hive = hivex.Hivex(sys.argv[2], write=True)
{"bcd": bcd, "system": system, "trust": trust}[sys.argv[1]](hive)
hive.commit(None)
