#!/bin/bash
# Unattended UEFI test: RAM-boot an image built with SPES_AUTOTEST=1, wait for it to warm-reset back
# into Android and print what it logged (ramoops console zone, see uefi/SpesOtgDxe/Diag.c).
#   tools/android/uefi_selftest.sh <image> [log file]
# Runs on the PC the phone is plugged into (Git Bash or Linux). Uses `fastboot boot` only: nothing is flashed.
IMG=${1:?image}; OUT=${2:-selftest.log}
export MSYS_NO_PATHCONV=1
[ -f "$IMG" ] || { echo "no image: $IMG" >&2; exit 1; }
command -v cygpath >/dev/null && IMG=$(cygpath -w "$IMG")          # Git Bash: fastboot.exe needs a Windows path

in_fastboot() { fastboot devices | grep -q fastboot; }
wait_for() { # seconds, command...
    local n=$1; shift
    for _ in $(seq 1 "$n"); do "$@" && return 0; sleep 1; done; return 1
}
android_up() { adb shell getprop sys.boot_completed 2>/dev/null | grep -q 1; }

in_fastboot || adb reboot bootloader
wait_for 60 in_fastboot || { echo "phone did not reach fastboot" >&2; exit 1; }
[ "$(fastboot getvar is-userspace 2>&1 | awk '/is-userspace/{print $2}' | tr -d '\r')" != yes ] || { echo "this is fastbootd, need the bootloader" >&2; exit 1; }
fastboot boot "$IMG" || exit 1
sleep 15
for _ in $(seq 1 240); do
    android_up && break
    # the reset may land in fastboot: continue to Android, still a warm path
    if in_fastboot; then echo "back in fastboot, rebooting to Android"; fastboot reboot; sleep 15; fi
    sleep 1
done
android_up || { echo "Android did not come back" >&2; exit 1; }
# the same copies are in two zones, each with its own (unprotected) header: take the first one that survived
adb exec-out "su -c 'cd /sys/fs/pstore; cat console-ramoops-0 2>/dev/null || cat pmsg-ramoops-0 2>/dev/null'" > "$OUT.raw"
[ -s "$OUT.raw" ] || { echo "no log survived (both ramoops headers lost, or the test never ran)" >&2; exit 1; }
# PY=<python> picks the interpreter (e.g. a venv); otherwise the first one that runs (skips the Microsoft Store stub)
[ -n "$PY" ] || for PY in python3 python py; do "$PY" -c 1 2>/dev/null && break; done
DEC=$(dirname "$0")/ramlog.py
command -v cygpath >/dev/null && DEC=$(cygpath -w "$DEC")
"$PY" "$DEC" < "$OUT.raw" > "$OUT"
wc "$OUT"
