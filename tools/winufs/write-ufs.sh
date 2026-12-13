#!/bin/bash
# Write the images of build-ufs.ps1 to the partitions esp and win of a phone that is in recovery (root adb).
#   write-ufs.sh <image folder> <gpt folder of gpt.py image> <apply_image binary>
# ERASES esp and win, nothing else: the phone's partition table must be the one the images were built for, and
# apply_image checks name and size of the partition again. Every partition is read back.
set -e
export MSYS_NO_PATHCONV=1
PIECE=$((256 << 20))
IMG=${1:?image folder}; GPT=${2:?gpt folder}; APPLY=${3:?apply_image}
win() { cygpath -w "$1" 2>/dev/null || echo "$1"; }
[ "$(adb get-state | tr -d '\r')" = recovery ] || { echo "the phone must be in recovery"; exit 1; }
# the entries of esp (17) and win (18) without the type of esp, which differs for the build
entries() { { dd bs=1 skip=$((8192 + 16*128 + 16)) count=112; } 2>/dev/null <"$1"; dd bs=1 skip=$((8192 + 17*128)) count=128 2>/dev/null <"$1"; }
T=$(mktemp); trap 'rm -f "$T"' EXIT
adb exec-out "dd if=/dev/block/sda bs=4096 count=6 2>/dev/null" > "$T"
[ "$(stat -c %s "$T")" = 24576 ] && [ "$(entries "$T" | sha256sum)" = "$(entries "$GPT/primary.bin" | sha256sum)" ] || { echo "the phone's partition table does not match the images"; exit 1; }
adb push "$(win "$APPLY")" /tmp/apply_image >/dev/null
adb shell "chmod 755 /tmp/apply_image"
for p in ${PARTS:-win esp}; do
    want=$(awk -v p=$p '$2 == p {print $1}' "$IMG/SHA256"); [ ${#want} = 64 ]
    echo "writing $p ($(($(stat -c %s "$IMG/$p.img") >> 20)) MB)"
    # one long stream broke off half way: send pieces, each checked on the phone, to a writer that reads from a pipe
    adb shell "rm -f /tmp/apply_image.txt /tmp/pipe; mkfifo /tmp/pipe
        setsid sleep 7200 > /tmp/pipe < /dev/null 2> /dev/null &
        echo \$! > /tmp/holder
        setsid /tmp/apply_image /dev/block/by-name/$p $p < /tmp/pipe > /dev/null 2>&1 &
        sleep 1"
    size=$(stat -c %s "$IMG/$p.img"); n=$(((size + PIECE - 1) / PIECE)); PART="$IMG/part.tmp"
    for ((k = 0; k < n; k++)); do
        dd if="$IMG/$p.img" of="$PART" bs=$PIECE skip=$k count=1 2>/dev/null
        sum=$(sha256sum < "$PART" | cut -c1-64); ok=
        for try in 1 2 3 4 5; do
            timeout 120 adb push "$(win "$PART")" /tmp/part >/dev/null 2>&1 || true
            [ "$(adb shell "sha256sum /tmp/part" 2>/dev/null | cut -c1-64)" = "$sum" ] && { ok=1; break; }
            echo "piece $k: try $try failed"; sleep 5
        done
        [ "$ok" ] || { echo "piece $k could not be sent"; exit 1; }
        r=$(adb shell "tail -n 1 /tmp/apply_image.txt; pidof apply_image >/dev/null && cat /tmp/part > /tmp/pipe && echo FED" | tr -d '\r')
        case "$r" in *FAILED*) echo "$r"; exit 1;; *FED) ;; *) echo "the writer stopped: $r"; exit 1;; esac
        echo "$p: $((k + 1)) of $n pieces"
    done
    for i in $(seq 120); do r=$(adb shell tail -n 1 /tmp/apply_image.txt | tr -d '\r'); case "$r" in OK*|FAILED*) break;; esac; sleep 2; done
    adb shell 'kill $(cat /tmp/holder); rm -f /tmp/part /tmp/pipe /tmp/holder'; rm -f "$PART"
    echo "$r"; case "$r" in OK*) ;; *) exit 1;; esac
    got=$(adb shell "echo 3 > /proc/sys/vm/drop_caches; sha256sum /dev/block/by-name/$p" | cut -c1-64)
    [ "$got" = "$want" ] || { echo "$p read back wrong"; exit 1; }
    echo "$p verified"
done
echo "RESULT: OK"
