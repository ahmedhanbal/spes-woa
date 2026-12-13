#!/bin/bash
# Replace sources/boot.wim on the WINPE card in the phone, then RAM-boot the UEFI menu.
#   tools/winpe/update_card.sh <boot.wim> <menu image>
# Waits for the phone in recovery (TWRP / OrangeFox: adb is root there) or in Android (su). Flashes nothing.
WIM=${1:?boot.wim}; IMG=${2:?UEFI image}
export MSYS_NO_PATHCONV=1
win() { command -v cygpath >/dev/null && cygpath -w "$1" || echo "$1"; }
SUM=$(sha256sum "$WIM" | cut -d' ' -f1)
while :; do
    MODE=$(adb get-state 2>/dev/null | tr -d '\r')
    [ "$MODE" = recovery ] && break
    [ "$MODE" = device ] && adb shell getprop sys.boot_completed 2>/dev/null | grep -q 1 && break
    sleep 2
done
echo "phone is in: $MODE"; sleep 3
root() { if [ "$MODE" = recovery ]; then adb shell "$1"; else adb shell "su -c '$1'"; fi; }

# FAT32 volume label, read from the boot sector (recovery has no blkid)
root "dd if=/dev/block/mmcblk0p1 bs=1 skip=71 count=11 2>/dev/null" | grep -q '^WINPE ' || { echo "no WINPE card in the phone" >&2; exit 1; }
M=$(root "grep ^/dev/block/mmcblk0p1 /proc/mounts" | awk '{print $2; exit}' | tr -d '\r')     # recovery: usually /sdcard1
if [ "$MODE" = recovery ] && [ -n "$M" ]; then
    echo "card is mounted at $M"
    adb push "$(win "$WIM")" "$M/sources/boot.new" | tail -1
else
    [ -n "$M" ] && root "sm unmount public:179,1"
    adb push "$(win "$WIM")" /data/local/tmp/boot.new | tail -1
    M=/data/local/tmp/sd
    root "mkdir -p $M && mount -t vfat /dev/block/mmcblk0p1 $M && cp /data/local/tmp/boot.new $M/sources/boot.new; rm -f /data/local/tmp/boot.new"
fi
root "sync; echo 3 > /proc/sys/vm/drop_caches"
root "sha256sum $M/sources/boot.new" | grep -q "$SUM" || { echo "copy on the card does not match, old boot.wim kept" >&2; exit 1; }
root "mv -f $M/sources/boot.new $M/sources/boot.wim && sync && ls -l $M/sources && umount $M"
echo "card updated and verified"
adb reboot bootloader
for _ in $(seq 1 60); do fastboot devices | grep -q fastboot && break; sleep 1; done
fastboot boot "$(win "$IMG")"
