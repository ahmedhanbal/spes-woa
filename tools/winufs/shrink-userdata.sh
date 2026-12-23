#!/bin/bash
# Makes room for Windows on the phone's own storage: shrinks Android's userdata without formatting it and adds the partitions
# esp (300 MB) and win behind it. Redmi Note 11 (spes) only.
#   shrink-userdata.sh <work folder> <GB for Windows, 25 or more>
# Run it on the PC (Git Bash or Linux; needs adb and python3, or PYTHON=python) with the phone in OrangeFox and DATA DECRYPTED: enter the
# pattern or passcode in OrangeFox first. Every change asks for "yes".
#
# THIS CAN COST ALL DATA ON THE PHONE. Copy everything you need to another device first.
# Do not start Android between the shrink and the new table: Android grows userdata to the full partition at every start.
set -e
export MSYS_NO_PATHCONV=1
HERE=$(cd "$(dirname "$0")" && pwd); W=${1:?work folder}; GB=${2:?GB for Windows}
PY=${PYTHON:-python3}; TOOL=${TOOL:-$HERE/f2fs_shrink}; UD=/dev/block/mapper/userdata; RO=/tmp/rotest
win() { cygpath -w "$1" 2>/dev/null || echo "$1"; }
die() { echo; echo "STOPPED: $*"; exit 1; }
ask() { echo; echo "$1"; read -r -p 'Type "yes" to go on: ' a; [ "$a" = yes ] || die "nothing was changed in this step"; }
sh1() { adb shell "$1" | tr -d '\r'; }
sum() { sha256sum < "$1" | cut -c1-64; }
# read <device> <first 4K block> <blocks> <file>: twice, both must agree
get() {
    adb exec-out "dd if=$1 bs=4096 skip=$2 count=$3 2>/dev/null" > "$4"
    [ "$(stat -c %s "$4")" = $(($3 * 4096)) ] || die "short read from $1"
    [ "$(sh1 "dd if=$1 bs=4096 skip=$2 count=$3 2>/dev/null | sha256sum" | cut -c1-64)" = "$(sum "$4")" ] || die "$1 was read wrong"
}
send() { adb push "$(win "$1")" "$2" >/dev/null; [ "$(sh1 "sha256sum $2" | cut -c1-64)" = "$(sum "$1")" ] || die "$2 was sent wrong"; }
unmount() { sh1 "sync; umount /sdcard 2>/dev/null; umount /data/media 2>/dev/null; umount /data 2>/dev/null; true"; [ -z "$(sh1 "grep '^$DM ' /proc/mounts")" ] || die "/data is still in use. Restart OrangeFox, decrypt again and start over."; }
mounts_ro() { [ "$(sh1 "mkdir -p $RO; mount -t f2fs -o ro,norecovery $UD $RO && ls $RO >/dev/null && umount $RO && echo ok")" = ok ]; }
check() { sh1 "fsck.f2fs --dry-run $UD > /tmp/fsck.txt 2>&1; echo rc \$?; grep -iE 'error|fail|assert|corrupted' /tmp/fsck.txt"; }
healthy() { [ "$(echo "$1" | head -n 1)" = "rc 0" ] && ! echo "$1" | grep -iE 'error|fail|assert' && echo "$1" | grep -q "other corrupted bugs.*\[Ok"; }

echo "== 1/7 phone"
[[ $GB =~ ^[0-9]+$ ]] && [ "$GB" -ge 25 ] || die "Windows needs at least 25 GB"
[ -f "$TOOL" ] || die "f2fs_shrink is missing next to this script"
[ "$(adb get-state 2>/dev/null | tr -d '\r')" = recovery ] || die "the phone must be in OrangeFox and connected by USB"
case "$(sh1 'getprop ro.product.device')" in spes|spesn) ;; *) die "this is not a spes";; esac
b=$(sh1 'cat /sys/class/power_supply/battery/capacity'); [ "$b" -ge 50 ] || die "charge the phone to 50 % or more ($b %)"
SDA=/dev/block/sda; P=$(sh1 'readlink -f /dev/block/by-name/userdata')
[ "$P" = /dev/block/sda16 ] || die "userdata is $P, expected sda16: another partition layout"
[ -z "$(sh1 'ls /dev/block/by-name | grep -xE "esp|win"')" ] || die "the partitions esp or win are already there"
echo
echo "Data must be decrypted: if OrangeFox asks for your pattern or passcode, enter it on the phone now."
read -r -p 'Press Enter when you see your files in the OrangeFox file manager. '
DM=$(sh1 "readlink -f $UD")
case "$DM" in /dev/block/dm-*) ;; *) die "data is not decrypted: enter the pattern or passcode in OrangeFox";; esac
[ -n "$(sh1 "grep '^$DM /data f2fs ' /proc/mounts")" ] || die "/data is not mounted as F2FS: decrypt it in OrangeFox first"
# file names stay scrambled until the pattern was entered
[ "$(sh1 '[ -d /data/media/0/Android ] && echo ok')" = ok ] || die "your files are still encrypted: enter the pattern or passcode in OrangeFox"
echo "phone ok, data decrypted, battery $b %"

echo "== 2/7 backup of the partition table"
mkdir -p "$W"; [ ! -e "$W/primary.bin" ] || die "$W already holds a backup: use a new folder"
LAST=$(($(sh1 "blockdev --getsize64 $SDA") / 4096 - 5))
get $SDA 0 6 "$W/primary.bin"; get $SDA $LAST 5 "$W/backup.bin"
get $UD 0 2 "$W/superblock-before.bin"
OLD=$("$PY" -c 'import struct,sys; print(struct.unpack_from("<Q", open(sys.argv[1],"rb").read(), 1024+36)[0])' "$(win "$W/superblock-before.bin")" | tr -d '\r')
NEW=$(((OLD - GB * 262144 - 300 * 256 - 1024) / 512 * 512))
FREE=$(sh1 "df -k /data | tail -n 1" | awk '{print $(NF-2)}')
echo "saved in $W: copy this folder to a safe place"
echo "userdata $((OLD / 262144)) GB -> $((NEW / 262144)) GB, free now $((FREE / 1048576)) GB"
[ "$FREE" -ge $(((GB + 5) * 1048576)) ] || die "not enough free space: $((GB + 5)) GB must be free in Android"

echo "== 3/7 check of the file system, changes nothing (about 1 minute)"
unmount; r=$(check); healthy "$r" || die "the file system has errors: $r"
echo "file system ok"

echo "== 4/7 shrink"
ask "Now userdata is made smaller. It takes some minutes. Do not touch the phone or the cable. ALL DATA CAN BE LOST: is your backup complete?"
send "$TOOL" /tmp/f2fs_shrink
sh1 "chmod 755 /tmp/f2fs_shrink; mount -t f2fs -o noatime,nosuid,nodev,discard,inlinecrypt $UD /data || exit 1
     setsid nohup /tmp/f2fs_shrink /data $NEW > /tmp/shrink.txt 2>&1 < /dev/null & sleep 1"
while :; do
    r=$(timeout 15 adb shell 'cat /tmp/shrink.txt; pidof f2fs_shrink >/dev/null && echo busy' 2>/dev/null | tr -d '\r') || true
    case "$r" in *result*|*refused*|*usage*) break;; "") echo "no answer from the phone, waiting";; *busy*) printf .;; *) break;; esac
    sleep 5
done
echo; echo "$r" | grep -q "result 0 OK" || die "the shrink failed ($r). The partition table is unchanged. Check with step 3 before you start Android."

echo "== 5/7 leftovers of the shrink"
unmount
get $UD 0 2 "$W/superblock.bin"
read -r CP N <<< "$("$PY" "$(win "$HERE/f2fs_journal.py")" where "$(win "$W/superblock.bin")" | tr -d '\r')"
get $UD "$CP" "$N" "$W/checkpoint.bin"
r=$("$PY" "$(win "$HERE/f2fs_journal.py")" fix "$(win "$W/superblock.bin")" "$(win "$W/checkpoint.bin")" "$(win "$W/fixed-block.bin")" | tr -d '\r') ||
    die "the leftovers could not be checked. DO NOT START ANDROID, it could offer a factory reset. Keep $W and ask for help."
case "$r" in
clean) echo "none";;
"fix "*)
    B=${r#fix }; get $UD "$B" 1 "$W/original-block.bin"
    echo "the kernel left empty records of the removed area, userdata would not mount: repairing block $B"
    send "$W/fixed-block.bin" /tmp/fix.bin
    sh1 "dd if=/tmp/fix.bin of=$UD bs=4096 seek=$B count=1 conv=notrunc 2>/dev/null; sync; echo 3 > /proc/sys/vm/drop_caches"
    get $UD "$B" 1 "$W/readback.bin"; [ "$(sum "$W/readback.bin")" = "$(sum "$W/fixed-block.bin")" ] || die "the repair was not written. DO NOT START ANDROID.";;
*) die "unexpected answer: $r. DO NOT START ANDROID.";;
esac
mounts_ro || die "userdata does not mount. DO NOT START ANDROID. Keep $W and ask for help."
r=$(check); healthy "$r" || die "the file system has errors after the shrink: $r. DO NOT START ANDROID."
echo "userdata mounts and is ok"

echo "== 6/7 partition table"
"$PY" "$(win "$HERE/gpt.py")" add "$(win "$W/primary.bin")" "$(win "$W/backup.bin")" "$(win "$W/superblock.bin")" "$(win "$W/new")"
"$PY" "$(win "$HERE/gpt.py")" image "$(win "$W/new/primary.bin")" "$(win "$W/new/backup.bin")" "$(win "$W/image")"
get $SDA 0 6 "$W/now.bin"; [ "$(sum "$W/now.bin")" = "$(sum "$W/primary.bin")" ] || die "the partition table changed in the meantime"
ask "Now the new partition table is written. If you stop here, Android simply grows userdata back at its next start."
send "$W/new/primary.bin" /tmp/new-primary.bin; send "$W/new/backup.bin" /tmp/new-backup.bin
sh1 "dd if=/tmp/new-backup.bin of=$SDA bs=4096 seek=$LAST conv=notrunc 2>/dev/null; sync
     dd if=/tmp/new-primary.bin of=$SDA bs=4096 conv=notrunc 2>/dev/null; sync; echo 3 > /proc/sys/vm/drop_caches"
get $SDA 0 6 "$W/now.bin"; get $SDA $LAST 5 "$W/now-backup.bin"
[ "$(sum "$W/now.bin")" = "$(sum "$W/new/primary.bin")" ] && [ "$(sum "$W/now-backup.bin")" = "$(sum "$W/new/backup.bin")" ] ||
    die "the table was not written correctly. DO NOT RESTART THE PHONE. Write $W/primary.bin to block 0 and $W/backup.bin to block $LAST of $SDA."
echo "written and read back"

echo "== 7/7 restart into recovery"
ask "The phone restarts into OrangeFox, so that it uses the new table."
adb reboot recovery; sleep 15
for i in $(seq 60); do [ "$(adb get-state 2>/dev/null | tr -d '\r')" = recovery ] && break; sleep 2; done; sleep 10
sh1 'for p in userdata esp win; do d=$(readlink -f /dev/block/by-name/$p); echo "$p $d $(($(blockdev --getsize64 $d) / 1048576)) MB"; done'
[ "$(sh1 'ls /dev/block/by-name | grep -cxE "esp|win"')" = 2 ] || die "esp and win do not show up"
echo
echo "RESULT: OK. Start Android now and check your apps and files. Then build Windows with build-ufs.ps1 -Gpt $W/image."
echo "Never write the old table back after Windows is installed."
