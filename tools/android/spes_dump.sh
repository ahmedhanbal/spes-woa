#!/system/bin/sh
# spes_dump.sh - collect everything needed to port Windows on ARM to a Redmi Note 11 (spes, SM6225)
# Needs root. POSIX sh / mksh / toybox only (no bash, awk or dtc required).
#
#   su -c sh /sdcard/Download/spes_dump.sh            # main dump (safe to share)
#   su -c sh /sdcard/Download/spes_dump.sh --fw       # + firmware partitions (abl, xbl_config, aop, devcfg, hyp, tz ...)
#   su -c sh /sdcard/Download/spes_dump.sh --backup   # + PRIVATE backup (modemst1/2, fsg, persist ...) in a separate tarball
#   su -c sh /sdcard/Download/spes_dump.sh --all
#
# Output: spes_dump_<ts>.tar.gz in /sdcard/Download (falls back to /data/local/tmp).
# Env overrides (for testing): WORKROOT=/path DESTDIR=/path

PATH=/system/bin:/system/xbin:/vendor/bin:/data/adb/magisk:/data/adb/ksu/bin:$PATH:/sbin
FW=0; BACKUP=0
for a in "$@"; do
  case "$a" in
    --fw) FW=1 ;;
    --backup) BACKUP=1 ;;
    --all) FW=1; BACKUP=1 ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
  esac
done

[ "$(id -u)" = 0 ] || { echo "Run as root:  su -c sh $0"; exit 1; }

TS=$(date +%Y%m%d_%H%M%S)
WORKROOT=${WORKROOT:-/data/local/tmp}
DESTDIR=${DESTDIR:-/sdcard/Download}
NAME=spes_dump_$TS
OUT=$WORKROOT/$NAME
mkdir -p "$OUT/memmap" "$OUT/dt" "$OUT/hw" "$OUT/sys" "$OUT/parts" "$OUT/debugfs" "$OUT/logs" || exit 1

say()  { printf '[*] %s\n' "$*"; }
have() { command -v "$1" >/dev/null 2>&1; }
cat_to() { [ -r "$1" ] && cat "$1" > "$OUT/$2" 2>/dev/null; }          # src dest(relative to OUT)
sh_to()  { d="$1"; shift; sh -c "$*" > "$OUT/$d" 2>&1; }               # dest, shell command string
redact() { sed -E 's/([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}/XX:XX:XX:XX:XX:XX/g'; }
hexof()  { od -An -v -tx1 "$1" 2>/dev/null | tr -d ' \n'; }
TMO=""; have timeout && TMO="timeout 25"

# ---------------------------------------------------------------- identity
say "device identity"
getprop | grep -viE 'serial|imei|meid|macaddr|\.mac|bdaddr|wifi\.address|ro\.boot\.(sn|psn)' > "$OUT/sys/getprop.txt"
sh_to sys/uname.txt 'uname -a'
cat_to /proc/version sys/proc_version.txt
sed -E 's/(serialno|cpuid)=[^ ]*/\1=REDACTED/g' /proc/cmdline > "$OUT/sys/cmdline.txt" 2>/dev/null
cat_to /proc/cpuinfo sys/cpuinfo.txt
cat_to /proc/meminfo sys/meminfo.txt
cat_to /proc/config.gz sys/kernel_config.gz
cat_to /proc/modules sys/modules.txt
cat_to /proc/devices sys/proc_devices.txt
cat_to /proc/bus/input/devices hw/input_devices.txt
for f in /sys/devices/soc0/*; do
  [ -f "$f" ] && printf '%s: %s\n' "$(basename "$f")" "$(cat "$f" 2>/dev/null)"
done > "$OUT/sys/soc0.txt" 2>/dev/null
SLOT=$(getprop ro.boot.slot_suffix)

# ---------------------------------------------------------------- memory map
say "memory map (iomem, memblock, DT memory + reserved-memory)"
cat_to /proc/iomem memmap/iomem.txt
cat_to /proc/ioports memmap/ioports.txt
cat_to /proc/zoneinfo memmap/zoneinfo.txt
cat_to /proc/vmallocinfo memmap/vmallocinfo.txt
grep -E 'System RAM|reserved|Kernel|Crash' "$OUT/memmap/iomem.txt" > "$OUT/memmap/iomem_ram_reserved.txt" 2>/dev/null

# debugfs (memblock, pinctrl, clocks, regulators, gpio ...)
if [ ! -d /sys/kernel/debug/pinctrl ] && [ ! -d /sys/kernel/debug/memblock ]; then
  mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null
fi
D=/sys/kernel/debug
cat_to $D/memblock/memory memmap/memblock_memory.txt
cat_to $D/memblock/reserved memmap/memblock_reserved.txt
cat_to $D/gpio debugfs/gpio.txt
cat_to $D/clk/clk_summary debugfs/clk_summary.txt
cat_to $D/regulator/regulator_summary debugfs/regulator_summary.txt
cat_to $D/devices_deferred debugfs/devices_deferred.txt
cat_to $D/pinctrl/pinctrl-maps debugfs/pinctrl_maps.txt
cat_to $D/pinctrl/pinctrl-handles debugfs/pinctrl_handles.txt
cat_to $D/pinctrl/pinctrl-devices debugfs/pinctrl_devices.txt
for p in "$D"/pinctrl/*/; do
  [ -d "$p" ] || continue
  pn=$(basename "$p")
  for f in pinmux-pins pinconf-pins pins gpio-ranges; do
    cat_to "$p$f" "debugfs/pinctrl_${pn}_$f.txt"
  done
done
ls -l "$D" > "$OUT/debugfs/ls_debugfs.txt" 2>&1
cat_to /proc/interrupts hw/interrupts.txt

# Device tree
say "device tree (raw tree + decoded text)"
DT=/sys/firmware/devicetree/base
if [ -d "$DT" ]; then
  ( cd "$DT" && find . -type d ) | while read -r d; do mkdir -p "$OUT/dt/raw/$d"; done
  ( cd "$DT" && find . -type f ) | while read -r f; do cat "$DT/$f" > "$OUT/dt/raw/$f" 2>/dev/null; done
  cat_to /sys/firmware/fdt dt/live.dtb
  have dtc && dtc -I fs -O dts -o "$OUT/dt/live.dts" "$DT" 2>"$OUT/dt/dtc_err.txt"

  dt_text() {   # <root dir>  -> one "path = value" line per property
    base="$1"
    find "$base" -type f 2>/dev/null | sort | while read -r f; do
      rel=${f#$base/}
      if [ ! -s "$f" ]; then
        printf '%s = <empty>\n' "$rel"
      elif [ "$(od -An -N1 -tx1 "$f" | tr -d ' ')" != 00 ] && [ -z "$(tr -d '[:print:]\000' < "$f")" ]; then
        printf '%s = "%s"\n' "$rel" "$(tr '\000' ' ' < "$f")"
      else
        printf '%s = <%s>\n' "$rel" "$(hexof "$f")"
      fi
    done
  }
  split_reg() { # <hex string>  (assumes #address-cells=2, #size-cells=2)
    h="$1"; i=1; len=${#h}
    while [ $((i + 31)) -le "$len" ]; do
      base=$(printf %s "$h" | cut -c$i-$((i + 15)))
      size=$(printf %s "$h" | cut -c$((i + 16))-$((i + 31)))
      printf '    base=0x%s size=0x%s\n' "$base" "$size"
      i=$((i + 32))
    done
  }
  say "decoding DT to text (a minute or so)"
  dt_text "$DT" > "$OUT/dt/dt_text.txt"

  {
    echo "# /memory* nodes"
    for n in "$DT"/memory*; do
      [ -e "$n/reg" ] || continue
      echo "$(basename "$n"): reg=$(hexof "$n/reg")"; split_reg "$(hexof "$n/reg")"
    done
    echo
    echo "# /reserved-memory (node name carries the unit address; no-map/reusable shown as flags)"
    for n in "$DT"/reserved-memory/*/; do
      [ -d "$n" ] || continue
      nn=$(basename "$n"); flags=""
      [ -e "$n/no-map" ] && flags="$flags no-map"
      [ -e "$n/reusable" ] && flags="$flags reusable"
      echo "$nn  [$flags ]  compatible=$(tr '\000' ' ' < "$n/compatible" 2>/dev/null)"
      [ -e "$n/reg" ] && { echo "  reg=$(hexof "$n/reg")"; split_reg "$(hexof "$n/reg")"; }
      [ -e "$n/size" ] && echo "  size(dynamic)=$(hexof "$n/size")"
      [ -e "$n/alloc-ranges" ] && echo "  alloc-ranges=$(hexof "$n/alloc-ranges")"
      [ -e "$n/alignment" ] && echo "  alignment=$(hexof "$n/alignment")"
    done
  } > "$OUT/memmap/dt_memory_reserved.txt" 2>&1
else
  say "no /sys/firmware/devicetree on this kernel"
fi

# ACPI: Android has none; record that, the DSDT is built from the DT/platform data below
{ echo "Android does not expose ACPI. Use dt/dt_text.txt + hw/bus_platform.txt (unit addresses)"
  echo "+ hw/bus_i2c.txt + debugfs/pinctrl_*  to write/verify the DSDT."
  ls -l /sys/firmware/acpi 2>&1; } > "$OUT/sys/acpi_note.txt"

# ---------------------------------------------------------------- partitions
say "partition table + boot/dtbo images"
BYN=""
for c in /dev/block/by-name /dev/block/bootdevice/by-name; do [ -d "$c" ] && { BYN=$c; break; }; done
if [ -n "$BYN" ]; then
  ls -l "$BYN" > "$OUT/sys/by_name.txt" 2>&1
  cat_to /proc/partitions sys/proc_partitions.txt
  for lun in sda sdb sdc sdd sde sdf; do
    [ -b /dev/block/$lun ] && dd if=/dev/block/$lun of="$OUT/parts/gpt_$lun.bin" bs=4096 count=6 2>/dev/null
    [ -r /sys/block/$lun/size ] && printf '%s sectors(512)=%s\n' "$lun" "$(cat /sys/block/$lun/size)" >> "$OUT/sys/lun_sizes.txt"
  done
  dump_part() { p="$BYN/$1"; [ -e "$p" ] || return 1; dd if="$p" of="$2/$1.img" bs=1048576 2>/dev/null; }
  for n in boot vendor_boot dtbo init_boot; do
    for s in "$SLOT" ""; do dump_part "$n$s" "$OUT/parts" && break; done
  done
  if [ "$FW" = 1 ]; then
    say "firmware partitions"
    for n in abl xbl xbl_config aop devcfg hyp tz qupfw uefisecapp imagefv shrm featenabler cmnlib cmnlib64 keymaster multiimgoem; do
      for s in "$SLOT" "_a" ""; do dump_part "$n$s" "$OUT/parts" && break; done
    done
  fi
  have sha256sum && ( cd "$OUT/parts" && sha256sum * > SHA256SUMS 2>/dev/null )
else
  say "by-name directory not found"
fi

# ---------------------------------------------------------------- buses / peripherals
say "buses (platform = unit addresses, i2c, spi, spmi ...)"
for bus in platform i2c spi spmi slimbus; do
  [ -d /sys/bus/$bus/devices ] || continue
  for d in /sys/bus/$bus/devices/*; do
    [ -e "$d" ] || continue
    printf '%s | name=%s | of_node=%s | driver=%s\n' "$(basename "$d")" \
      "$(cat "$d/name" 2>/dev/null)" \
      "$(readlink "$d/of_node" 2>/dev/null | sed 's|.*/devicetree/base||')" \
      "$(readlink "$d/driver" 2>/dev/null | sed 's|.*/||')"
  done > "$OUT/hw/bus_$bus.txt"
done
ls -l /sys/class/i2c-dev /sys/class/spidev > "$OUT/hw/i2c_spi_dev_nodes.txt" 2>&1

say "power, thermal, display, remoteproc, touch, audio"
for ps in /sys/class/power_supply/*; do
  [ -d "$ps" ] || continue
  { echo "### $(basename "$ps")"; cat "$ps/uevent" 2>/dev/null; echo; }
done > "$OUT/hw/power_supply.txt"
for tz in /sys/class/thermal/thermal_zone*; do
  [ -d "$tz" ] && printf '%s %s %s\n' "$(basename "$tz")" "$(cat "$tz/type" 2>/dev/null)" "$(cat "$tz/temp" 2>/dev/null)"
done > "$OUT/hw/thermal_zones.txt"
for rp in /sys/class/remoteproc/*; do
  [ -d "$rp" ] && printf '%s name=%s state=%s firmware=%s\n' "$(basename "$rp")" "$(cat "$rp/name" 2>/dev/null)" "$(cat "$rp/state" 2>/dev/null)" "$(cat "$rp/firmware" 2>/dev/null)"
done > "$OUT/hw/remoteproc.txt"
{ for f in /sys/class/graphics/fb0/*; do [ -f "$f" ] && printf '%s: %s\n' "$(basename "$f")" "$(cat "$f" 2>/dev/null | head -n 3)"; done; } > "$OUT/hw/fb0.txt" 2>&1
for c in /sys/class/drm/card0-*; do
  [ -d "$c" ] || continue
  cn=$(basename "$c")
  { echo "### $cn status=$(cat "$c/status" 2>/dev/null) enabled=$(cat "$c/enabled" 2>/dev/null)"; cat "$c/modes" 2>/dev/null; } >> "$OUT/hw/drm_connectors.txt"
  [ -s "$c/edid" ] && hexof "$c/edid" > "$OUT/hw/drm_${cn}_edid.hex"
done
ls -R /sys/class/backlight /sys/class/leds > "$OUT/hw/backlight_leds.txt" 2>&1
for b in /sys/class/backlight/*; do
  [ -d "$b" ] && printf '%s max=%s cur=%s\n' "$(basename "$b")" "$(cat "$b/max_brightness" 2>/dev/null)" "$(cat "$b/brightness" 2>/dev/null)" >> "$OUT/hw/backlight_leds.txt"
done
ls -R /sys/class/touch /proc/touchpanel /sys/devices/virtual/touch > "$OUT/hw/touch_sysfs.txt" 2>&1
cat_to /proc/asound/cards hw/asound_cards.txt
cat_to /proc/asound/pcm hw/asound_pcm.txt
have getevent && $TMO getevent -lp > "$OUT/hw/getevent_lp.txt" 2>&1        # touch axis ranges, key codes
have dumpsys && $TMO dumpsys display 2>&1 | head -n 300 > "$OUT/hw/dumpsys_display.txt"
have dumpsys && $TMO dumpsys sensorservice 2>&1 | head -n 200 > "$OUT/hw/dumpsys_sensors.txt"
have lsmod && lsmod > "$OUT/sys/lsmod.txt" 2>&1
ls -l /vendor_dlkm/lib/modules /vendor/lib/modules /vendor/lib/modules/1.1 > "$OUT/sys/module_files.txt" 2>&1

say "firmware file lists + touch/wifi firmware"
for d in /vendor/firmware /vendor/firmware_mnt /odm/firmware /vendor/firmware_mnt/image /vendor/etc/firmware; do
  [ -d "$d" ] && ls -lR "$d" 2>/dev/null
done > "$OUT/sys/firmware_files.txt"
mkdir -p "$OUT/touchfw"
find /vendor /odm -maxdepth 3 -type f \( -iname '*touch*' -o -iname 'ft*' -o -iname '*focal*' -o -iname '*goodix*' -o -iname '*nvt*' -o -iname '*novatek*' -o -iname '*himax*' \) -size -3000k 2>/dev/null | while read -r f; do
  cp "$f" "$OUT/touchfw/$(printf %s "$f" | tr '/' '_')" 2>/dev/null
done

# ---------------------------------------------------------------- logs
say "kernel log"
dmesg 2>/dev/null | redact > "$OUT/logs/dmesg.txt"
grep -iE 'smmu|iommu|reserved|carve|memory|ufs|panel|dsi|mdss|touch|fts|i2c|spmi|pmic|charger|bq2|rt17|fsa|usb|dwc3|typec|wcnss|wlan|cnss|remoteproc|subsys|pil|adsp|cdsp|modem' \
  "$OUT/logs/dmesg.txt" > "$OUT/logs/dmesg_hw_filtered.txt" 2>/dev/null
ls -l /sys/fs/pstore > "$OUT/logs/pstore_ls.txt" 2>&1
for f in /sys/fs/pstore/*; do [ -f "$f" ] && cp "$f" "$OUT/logs/pstore_$(basename "$f")" 2>/dev/null; done

# ---------------------------------------------------------------- summary
say "summary"
{
  echo "dump: $NAME   slot: ${SLOT:-<none>}"
  echo "device: $(getprop ro.product.device) / $(getprop ro.product.model)   rom: $(getprop ro.build.display.id)"
  echo "kernel: $(uname -r)"
  grep -E '^(machine|soc_id|revision|family|serial_number)' "$OUT/sys/soc0.txt" 2>/dev/null | grep -v serial
  grep -E 'MemTotal' "$OUT/sys/meminfo.txt" 2>/dev/null
  echo "--- cmdline hints (panel / bootdevice / hw version)"
  tr ' ' '\n' < /proc/cmdline | grep -iE 'dsi|panel|msm_drm|hwc|hwversion|baseband|bootdevice|slot|memblock' 
  echo "--- System RAM / reserved from iomem"
  cat "$OUT/memmap/iomem_ram_reserved.txt" 2>/dev/null | head -n 60
  echo "--- i2c devices"
  cat "$OUT/hw/bus_i2c.txt" 2>/dev/null
  echo "--- debugfs available: $([ -d $D/pinctrl ] && echo yes || echo NO)  dt available: $([ -d $DT ] && echo yes || echo NO)"
} > "$OUT/SUMMARY.txt" 2>&1

# ---------------------------------------------------------------- optional private backup
BK_MSG=""
if [ "$BACKUP" = 1 ] && [ -n "$BYN" ]; then
  say "PRIVATE critical-partition backup (IMEI/calibration - do NOT share)"
  BKN=spes_critical_backup_$TS
  mkdir -p "$WORKROOT/$BKN"
  for n in modemst1 modemst2 fsg persist devinfo cdt ddr misc nvdata nvram frp; do
    for s in "$SLOT" "_a" ""; do dump_part "$n$s" "$WORKROOT/$BKN" && break; done
  done
  cp "$OUT"/parts/gpt_*.bin "$WORKROOT/$BKN/" 2>/dev/null
  have sha256sum && ( cd "$WORKROOT/$BKN" && sha256sum * > SHA256SUMS 2>/dev/null )
  BK_MSG="$WORKROOT/$BKN"
fi

# ---------------------------------------------------------------- pack
mkdir -p "$DESTDIR" 2>/dev/null; [ -w "$DESTDIR" ] || DESTDIR=$WORKROOT
pack() { # <dir name under WORKROOT>
  if tar -czf "$DESTDIR/$1.tar.gz" -C "$WORKROOT" "$1" 2>/dev/null; then echo "$DESTDIR/$1.tar.gz"
  elif tar -cf "$DESTDIR/$1.tar" -C "$WORKROOT" "$1" 2>/dev/null; then echo "$DESTDIR/$1.tar"
  else echo "$WORKROOT/$1 (left unpacked; tar failed)"; fi
}
R=$(pack "$NAME")
echo
echo "DONE  main dump : $R"
if [ -n "$BK_MSG" ]; then
  R2=$(pack "$(basename "$BK_MSG")")
  echo "      PRIVATE   : $R2   <- keep offline, contains IMEI/calibration"
fi
echo "Pull with:  adb pull \"$R\""
