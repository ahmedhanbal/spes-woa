#!/usr/bin/env python3
"""List the System32 files a program needs that Windows PE lacks, following imports (needs llvm-readobj, wimlib).

  pe_deps.py <install.esd> <index> <boot.wim> <index> <work dir> <file.exe|dll> [...]
Extracts them (and their en-US resources) into <work dir>/System32 and prints the names. API sets are skipped,
and files loaded by name at run time cannot be seen here.
"""
import os
import re
import subprocess
import sys

esd, ei, wim, wi, work, *todo = sys.argv[1:]


def listing(image, index):
    out = subprocess.run(["wimdir", image, index], capture_output=True, text=True, check=True).stdout
    return {os.path.basename(p).lower(): p for p in out.splitlines()
            if re.match(r"/Windows/System32/(en-US/)?[^/]+$", p, re.I)}


full, pe = listing(esd, ei), listing(wim, wi)
dest, need = os.path.join(work, "System32"), {}
os.makedirs(os.path.join(dest, "en-US"), exist_ok=True)
while todo:
    name = todo.pop().lower()
    if name in need or name in pe or name.startswith(("api-ms-", "ext-ms-")):
        continue
    if name not in full:
        sys.stderr.write("not in the full image: %s\n" % name)
        continue
    need[name] = full[name]
    paths = [full[name]] + ([full[name + ".mui"]] if name + ".mui" in full else [])
    for p in paths:
        sub = "en-US" if p.lower().endswith(".mui") else ""
        subprocess.run(["wimlib-imagex", "extract", esd, ei, p, "--dest-dir=" + os.path.join(dest, sub), "--no-acls"],
                       stdout=subprocess.DEVNULL, check=True)
    got = subprocess.run(["llvm-readobj", "--coff-imports", os.path.join(dest, os.path.basename(full[name]))],
                         capture_output=True, text=True).stdout
    deps = re.findall(r"^\s*Name: (\S+\.(?:dll|drv|exe|sys))\s*$", got, re.M | re.I)
    print("%s <- %s" % (os.path.basename(full[name]), " ".join(sorted({d.lower() for d in deps if not d.lower().startswith(("api-ms", "ext-ms"))}))))
    todo += deps
print("add: " + " ".join(sorted(need)))
