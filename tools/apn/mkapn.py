"""Make drivers/SpesModem/apn_table.h from the GNOME mobile-broadband-provider-info list (public domain).

Source: https://gitlab.gnome.org/GNOME/mobile-broadband-provider-info  serviceproviders.xml
Usage:  python mkapn.py serviceproviders.xml ../../drivers/SpesModem/apn_table.h
"""
import re
import sys
import xml.etree.ElementTree as ET

# tried on the phone, goes before the list
FIRST = {(410, 3): [("ufone.pinternet", "", "")]}
MAX_PER_NETWORK = 6

table = {}
for gsm in ET.parse(sys.argv[1]).getroot().iter("gsm"):
    apns = []
    for a in gsm.findall("apn"):
        use = [u.get("type") for u in a.findall("usage")]
        if use and "internet" not in use:
            continue
        row = (a.get("value") or "", (a.findtext("username") or "").strip(), (a.findtext("password") or "").strip())
        if re.fullmatch(r"[A-Za-z0-9._-]{1,63}", row[0]) and all(re.fullmatch(r"[ -~]{0,40}", x) for x in row[1:]):
            apns.append(row)
    for n in gsm.findall("network-id"):
        key = (int(n.get("mcc")), int(n.get("mnc")))
        rows = table.setdefault(key, list(FIRST.get(key, [])))
        rows += [r for r in apns if r not in rows]


def q(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


out = ["/* Made by tools/apn/mkapn.py from GNOME mobile-broadband-provider-info (public domain). Do not edit. */",
       "typedef struct { UINT16 Mcc, Mnc; CONST CHAR8 *Apn, *User, *Pass; } APN_ROW;", "",
       "STATIC CONST APN_ROW mApnTable[] = {"]
count = 0
for (mcc, mnc), rows in sorted(table.items()):
    for apn, user, pw in rows[:MAX_PER_NETWORK]:
        out.append(f"  {{ {mcc}, {mnc}, {q(apn)}, {q(user)}, {q(pw)} }},")
        count += 1
out += ["};", ""]
open(sys.argv[2], "w", newline="\n", encoding="ascii").write("\n".join(out))
print(count, "rows,", len(table), "networks,", len({k[0] for k in table}), "country codes")
