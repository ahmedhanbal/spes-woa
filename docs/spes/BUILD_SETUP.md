# Building the spes UEFI (stage 1: menu on the panel)

Needs a Linux machine (Ubuntu/Debian shown; Fedora/Arch also work via Mu-Silicium's setup_env.sh), ~15 GB free disk, internet.

## 1. Tools
    sudo apt update
    sudo apt install -y git build-essential clang llvm lld nasm uuid-dev mono-devel gcc-aarch64-linux-gnu \
        python3 python3-pip python3-venv python3-pil gettext curl android-sdk-libsparse-utils
    git clone https://android.googlesource.com/platform/system/tools/mkbootimg ~/work/mkbootimg
    export MKBOOTIMG_DIR=~/work/mkbootimg

## 2. Sources
    mkdir -p ~/work && cd ~/work
    git clone --recursive https://github.com/Project-Silicium/Mu-Silicium.git
    git clone <your spes-woa repo or unzip spes-woa.zip>   # -> ~/work/spes-woa
    cd Mu-Silicium
    python3 -m pip install -r pip-requirements.txt            # add --break-system-packages if pip refuses
    export CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu-

(`setup_env.sh` in Mu-Silicium does step 1's packages and the pip install for you.)

## 3. Build
    ~/work/spes-woa/uefi/build_spes_uefi.sh ~/work/Mu-Silicium ~/work/spes-uefi.img RELEASE

The script applies `mu-memorymap-spes.patch`, `mu-fat-fixes.patch`, `mu-spesotg.diff`, copies SpesOtgDxe and the
boot-graphics lib into `spesPkg`, swaps in `spes-DSDT-xhci.aml`, runs `build_uefi.py -d spes`, then repacks to boot header v4.

Expect first-run failures: the script and pins were inherited from tapas (known-good pins: Mu-Silicium e5f9ec06,
Mu_Basecore bb557081, Silicium-ACPI 9abca7f9, Binaries 203fb36b). If a patch fails against your checkout, check out
those submodule commits, or send the first error lines. The memory-map and OTG patches were dry-run against Mu-Silicium
HEAD be95643 (2026-10-04); `mu-fat-fixes.patch` (Mu_Basecore) was NOT dry-run.

## 4. Test (RAM only)
    adb reboot bootloader        # or: hold Vol- + Power
    fastboot boot ~/work/spes-uefi.img
Do not `fastboot flash` untested images. Before experimenting, run `su -c sh spes_dump.sh --backup` on the phone and keep that tarball offline.

## 5. What to capture if it fails
- Does the screen change at all? (black / Mi logo / reboot to fastboot / stuck)
- `fastboot getvar all` (remove serial before sharing), then after a hang: boot Android and `su -c "ls /sys/fs/pstore; cat /sys/fs/pstore/console-ramoops*"`
  (ramoops is at 0x5d000000, size 0x400000 on this firmware)
- The build log's last 40 lines if the build itself fails.
