#!/bin/bash
# Build the working spes UEFI (USB host + Windows boot) from a Mu-Silicium checkout.
# Run on the build laptop:  uefi/build_spes_uefi.sh ~/work/Mu-Silicium out.img [RELEASE|DEBUG]
# NOTE (spes): this script was inherited from the topaz/tapas port and renamed. It has NOT been run for spes yet.
#   The pins below are the tapas known-good ones; the patches were only dry-run (git apply --check) against upstream spesPkg.
# Known-good pins: Mu-Silicium e5f9ec06, Mu_Basecore bb557081, Silicium-ACPI 9abca7f9, Binaries 203fb36b.
# Result is boot header v4; test with `fastboot boot out.img` (never flash untested images).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
MU=${1:?Mu-Silicium path}; OUT=${2:?output image}; TARGET=${3:-RELEASE}
cd "$MU"

apply() { # repo-relative patch, git dir
    if git -C "$2" apply --reverse --check "$1" 2>/dev/null; then echo "already applied: $1"
    else git -C "$2" apply "$1" && echo "applied: $1"; fi
}
apply "$HERE/patches/mu-memorymap-spes.patch" .           # required: reserved AOP/CDSP/TZ/PIL RAM
apply "$HERE/patches/mu-fat-fixes.patch" Mu_Basecore        # FAT: reject oversized volumes, skip FAT12
apply "$HERE/patches/mu-usb-ss-retry.patch" Mu_Basecore      # UsbBusDxe: crash with a USB 3 device at USB 2 speed (CRLF patch)
apply "$HERE/patches/mu-boot-usb-first.patch" Common/Mu       # boot a USB drive before the SD card (CRLF patch)
apply "$HERE/patches/mu-spesotg.diff" .                    # SpesOtgDxe in dsc + DXE.inc
apply "$HERE/patches/mu-spes-xhci.diff" .                     # XhciPciEmulationDxe + XhciDxe in DXE.inc/APRIORI.inc

# mu_nasm (x86 assembler) is never used for AARCH64, and fetching it needs NuGet under Mono, which has no CA
# store on current Ubuntu (CERTIFICATE_VERIFY_FAILED). Take it out of the build scope.
sed -i 's/"scope": "edk2-build"/"scope": "unused-aarch64"/' Mu_Basecore/BaseTools/Bin/nasm_ext_dep.yaml

mkdir -p Platforms/Xiaomi/spesPkg/Drivers/SpesOtgDxe
cp "$HERE"/SpesOtgDxe/*.{c,h,inf} Platforms/Xiaomi/spesPkg/Drivers/SpesOtgDxe/
# SPES_AUTOTEST=1: unattended self-test image, logs to ramoops and warm-resets to Android (tools/android/uefi_selftest.sh)
[ -z "$SPES_AUTOTEST" ] || sed -i 's/-DSPES_CHG_MAX77729/& -DSPES_AUTOTEST/' Platforms/Xiaomi/spesPkg/Drivers/SpesOtgDxe/SpesOtgDxe.inf
# upstream boot picture + full-screen text mode (SpesBootGraphicsLib)
mkdir -p Platforms/Xiaomi/spesPkg/Library/SpesBootGraphicsLib
rm -f Platforms/Xiaomi/spesPkg/Library/SpesBootGraphicsLib/*.bmp
cp "$HERE"/SpesBootGraphicsLib/*.{c,inf} Platforms/Xiaomi/spesPkg/Library/SpesBootGraphicsLib/
sed -i '/FILE FREEFORM = 9A4C2E17-5B3D-4F81-A60E-7D12C9483B5F/,/^  }/d' Platforms/Xiaomi/spesPkg/spes.fdf   # old MiLogo.bmp
# WinRE-look touch menu bitmaps (uefi/winre/mkwinre.py, needs python3-pil), one FREEFORM file, RAW section order = WinRe.c
W=Platforms/Xiaomi/spesPkg/Drivers/SpesOtgDxe/winre
rm -rf $W
/usr/bin/python3 "$HERE/winre/mkwinre.py" $W
sed -i '/FILE FREEFORM = 5D0B7A63-2C84-4E19-B73F-910A6E52C428/,/^  }/d' Platforms/Xiaomi/spesPkg/spes.fdf   # rebuilt: the asset count changes
secs=$(for f in $W/winre_*.bmp; do printf '\\n    SECTION RAW = spesPkg/Drivers/SpesOtgDxe/winre/%s' "$(basename $f)"; done)
sed -i "s#^  !include QcomPkg/Extra.fdf.inc#&\\n\\n  FILE FREEFORM = 5D0B7A63-2C84-4E19-B73F-910A6E52C428 {$secs\\n  }#" Platforms/Xiaomi/spesPkg/spes.fdf
sed -i '/FILE FREEFORM = 2F6D81C4-7E19-4B3A-9C52-0BE46A17D893/,/^  }/d' Platforms/Xiaomi/spesPkg/spes.fdf   # old SiliciumText.bmp
rm -f Platforms/Xiaomi/spesPkg/Library/SpesBootGraphicsLib/SiliciumText.bmp
grep -q SpesBootGraphicsLib Platforms/Xiaomi/spesPkg/spes.dsc ||
    sed -i 's#^  ConfigurationMapLib|.*$#&\n  BootGraphicsLib|spesPkg/Library/SpesBootGraphicsLib/SpesBootGraphicsLib.inf#' Platforms/Xiaomi/spesPkg/spes.dsc

A=Silicium-ACPI/Platforms/Xiaomi/spes
[ -f $A/DSDT.aml.orig ] || cp $A/DSDT.aml $A/DSDT.aml.orig
cp "$HERE/acpi/spes-DSDT-xhci.aml" $A/DSDT.aml             # URS0 -> plain PNP0D10 XHCI, GPU0 (GPUE switch)
sed -i '/Common\/SSDT\.aml/d' $A/AcpiTables.inf            # drop dummy ACPI\SSDE device

# DXE.inc / APRIORI.inc must have the Qualcomm USB DXEs enabled (upstream default; do NOT use mu-nousb.diff)
if grep -q '^#NOUSB' Platforms/Xiaomi/spesPkg/Include/DXE.inc; then
    echo "DXE.inc has USB disabled (#NOUSB) - restore it first" >&2; exit 1
fi

export CLANGPDB_AARCH64_PREFIX=${CLANGPDB_AARCH64_PREFIX:-aarch64-linux-gnu-}
python3 build_uefi.py -d spes -r "$TARGET"
"$HERE/mu_v4pack.sh" Mu-spes.img "$OUT"
