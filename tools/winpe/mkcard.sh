#!/bin/bash
# Build an SD card image with a test Windows PE for spes. Runs on Linux/WSL, writes files only, never a device.
#   tools/winpe/mkcard.sh <mounted Windows 11 ARM64 22621/22631 ISO> <out.img> [card size in bytes]
#   tools/winpe/mkcard.sh <ISO> <out.wim>        only the modified boot.wim, to replace sources/boot.wim on a card
# DRIVERS=<dir> adds the SpesTouch CI artifacts found in <dir>/SpesTouch and <dir>/SpesVhf. The on-screen keyboard comes from the ISO.
# Needs: wimtools mtools dosfstools gdisk python3-hivex llvm
# 24H2 (26100) and later need ARMv8.1 and do not boot on this SoC.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ISO=${1:?mounted ISO}; OUT=${2:?output image}; SIZE=${3:-15634268160}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT

# image 1 = plain Windows PE (image 2 = Setup, which could repartition the phone)
wimlib-imagex info "$ISO/sources/boot.wim" 1 | grep -E "^(Name|Architecture|Build)"
wimlib-imagex info "$ISO/sources/boot.wim" 1 | grep -Eq "^Build: +226[23]1" || { echo "need build 22621 or 22631" >&2; exit 1; }
wimlib-imagex export "$ISO/sources/boot.wim" 1 "$T/boot.wim" --boot >/dev/null
wimlib-imagex extract "$T/boot.wim" 1 /Windows/System32/config/SYSTEM --dest-dir="$T" --no-acls >/dev/null
python3 "$HERE/hive.py" system "$T/SYSTEM"

# osk.exe with whatever DLLs PE lacks (its layout files in "Microsoft Shared/ink" are already in PE)
python3 "$HERE/pe_deps.py" "$ISO/sources/install.esd" 1 "$ISO/sources/boot.wim" 1 "$T/osk" osk.exe 2>/dev/null

# hidvhf.inf (the HID side of SpesTouch) includes mshidkmdf.inf; PE has the .sys but not the .inf
wimlib-imagex extract "$ISO/sources/install.esd" 1 /Windows/INF/mshidkmdf.inf --dest-dir="$T" --no-acls >/dev/null 2>&1
STORE=$(wimdir "$ISO/sources/install.esd" 1 | grep -iE "/FileRepository/mshidkmdf\.inf_arm64_[^/]+$")

cat > "$T/cmds" <<W
add '$T/mshidkmdf.inf' /Windows/INF/mshidkmdf.inf
add '$T/mshidkmdf.inf' '$STORE/mshidkmdf.inf'
add '$T/SYSTEM' /Windows/System32/config/SYSTEM
add '$HERE/winpeshl.ini' /Windows/System32/winpeshl.ini
add '$HERE/spes-init.cmd' /Windows/System32/spes-init.cmd
add '$HERE/spes.cmd' /Windows/System32/spes.cmd
W
(cd "$T/osk/System32" && find . -type f -printf '%P\n') | while read -r f; do
    echo "add '$T/osk/System32/$f' /Windows/System32/$f"
done >> "$T/cmds"
if [ -n "$DRIVERS" ]; then
    wimlib-imagex extract "$T/boot.wim" 1 /Windows/System32/config/SOFTWARE --dest-dir="$T" --no-acls >/dev/null
    python3 "$HERE/hive.py" trust "$T/SOFTWARE" "$DRIVERS/SpesTouch/spes-woa-test.cer"
    echo "add '$T/SOFTWARE' /Windows/System32/config/SOFTWARE" >> "$T/cmds"
    echo "add '$DRIVERS/SpesTouch' /spes/SpesTouch" >> "$T/cmds"
    echo "add '$DRIVERS/SpesVhf' /spes/SpesVhf" >> "$T/cmds"
fi
wimlib-imagex update "$T/boot.wim" 1 < "$T/cmds" >/dev/null
wimlib-imagex verify "$T/boot.wim" | tail -1
case "$OUT" in *.wim) cp "$T/boot.wim" "$OUT"; ls -l "$OUT"; exit 0;; esac
cp "$ISO/efi/microsoft/boot/bcd" "$T/BCD"; chmod u+w "$T/BCD"
python3 "$HERE/hive.py" bcd "$T/BCD"

# GPT, one FAT32 partition over the whole card, 1 MiB aligned
rm -f "$OUT"; truncate -s "$SIZE" "$OUT"
sgdisk -n 1:2048:0 -t 1:ef00 -c 1:WINPE "$OUT" >/dev/null
LAST=$(sgdisk -i 1 "$OUT" | awk '/Last sector/{print $3}')
mkfs.fat -F 32 -s 32 -n WINPE --offset 2048 "$OUT" $(( (LAST - 2048 + 1) / 2 )) >/dev/null
export MTOOLS_SKIP_CHECK=1
I="$OUT@@1M"
mmd -i "$I" ::/EFI ::/EFI/BOOT ::/EFI/Microsoft ::/EFI/Microsoft/Boot ::/boot ::/sources
mcopy -i "$I" "$ISO/efi/boot/bootaa64.efi" ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$I" "$T/BCD" ::/EFI/Microsoft/Boot/BCD
mcopy -i "$I" -s "$ISO/efi/microsoft/boot/fonts" "$ISO/efi/microsoft/boot/resources" ::/EFI/Microsoft/Boot/
mcopy -i "$I" "$ISO/boot/boot.sdi" ::/boot/boot.sdi
mcopy -i "$I" "$T/boot.wim" ::/sources/boot.wim
mdir -i "$I" -/ -b ::/ | grep -iE "efi$|BCD$|sdi$|wim$"
sgdisk -v "$OUT" | tail -2
ls -lsh "$OUT"
