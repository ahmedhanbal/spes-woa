#!/usr/bin/env python3
"""Offline edits for the test Windows PE (python3-hivex).

  hive.py bcd <BCD>        verbose boot, test signing on, stay on the crash screen
  hive.py system <SYSTEM>  partmgr SanPolicy = 4: keep internal disks offline, so Android's storage is never written
  hive.py trust <SOFTWARE> <cert.cer>
                           add a test-signing certificate to Root and TrustedPublisher (PE has no certutil)
  hive.py usb <SYSTEM> <SOFTWARE>
                           settings for the full Windows USB drive (tools/winusb/build-usb.ps1)
  hive.py internal <SYSTEM> <SOFTWARE>
                           the same for Windows on the phone's own storage (tools/winufs/build-ufs.ps1)
"""
import hashlib
import struct
import sys

import hivex

REG_BINARY, REG_DWORD, REG_MULTI_SZ = 3, 4, 7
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


def put(h, path, name, value):
    node = h.root()
    for part in path.split("\\"):
        node = child(h, node, part)
    if isinstance(value, int):
        kind, data = REG_DWORD, struct.pack("<I", value)
    else:
        kind, data = REG_MULTI_SZ, (value + "\0\0").encode("utf-16-le")
    # node_set_value adds or replaces one value and keeps the others
    h.node_set_value(node, {"key": name, "t": kind, "value": data})


def full(system_path, software_path, portable):
    h = hivex.Hivex(system_path, write=True)
    c = "ControlSet001\\"
    put(h, c + "Services\\partmgr\\Parameters", "SanPolicy", 4)          # internal disks stay offline, except the one Windows runs from
    if portable:
        put(h, c + "Control", "PortableOperatingSystem", 1)
        put(h, c + "Control", "BootDriverFlags", 0x14)                   # load the USB stack at boot
    put(h, c + "Control\\BitLocker", "PreventDeviceEncryption", 1)
    put(h, c + "Control\\CrashControl", "AutoReboot", 0)                  # keep the blue screen
    put(h, c + "Control\\Session Manager\\Power", "HiberbootEnabled", 0)
    put(h, c + "Control\\Session Manager\\Memory Management", "PagingFiles", "C:\\pagefile.sys 1024 1024")
    h.commit(None)
    h = hivex.Hivex(software_path, write=True)
    put(h, "Microsoft\\Windows\\CurrentVersion\\ReserveManager", "ShippedWithReserves", 0)
    put(h, "Microsoft\\Windows\\CurrentVersion\\OOBE", "BypassNRO", 1)
    h.commit(None)


if sys.argv[1] in ("usb", "internal"):
    full(sys.argv[2], sys.argv[3], sys.argv[1] == "usb")
    sys.exit(0)
hive = hivex.Hivex(sys.argv[2], write=True)
{"bcd": bcd, "system": system, "trust": trust}[sys.argv[1]](hive)
hive.commit(None)
