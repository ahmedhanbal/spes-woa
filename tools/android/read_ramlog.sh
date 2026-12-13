#!/bin/bash
# Wait for the phone (recovery, or Android with su) and print the log the UEFI or SpesTouch left in ramoops.
#   [PY=<python>] tools/android/read_ramlog.sh [raw output prefix]
OUT=${1:-ramlog}
while :; do
    MODE=$(adb get-state 2>/dev/null | tr -d '\r')
    [ "$MODE" = recovery ] && break
    [ "$MODE" = device ] && adb shell getprop sys.boot_completed 2>/dev/null | grep -q 1 && break
    sleep 2
done
echo "phone is in: $MODE"
DEC=$(cd "$(dirname "$0")" && pwd)/ramlog.py
command -v cygpath >/dev/null && DEC=$(cygpath -w "$DEC")
[ -n "$PY" ] || for PY in python3 python py; do "$PY" -c 1 2>/dev/null && break; done
export MSYS_NO_PATHCONV=1
for Z in console-ramoops-0 pmsg-ramoops-0; do
    C="cat /sys/fs/pstore/$Z 2>/dev/null"
    [ "$MODE" = recovery ] || C="su -c '$C'"
    adb exec-out "$C" > "$OUT.$Z"
    echo "== $Z: $(stat -c %s "$OUT.$Z") bytes"
    [ -s "$OUT.$Z" ] && "$PY" "$DEC" < "$OUT.$Z"
    echo
done
