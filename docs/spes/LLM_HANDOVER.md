# LLM handover: Windows 11 ARM64 on Redmi Note 11 (spes)

You are taking over a hardware port. The human (Ahmed) gives you only this repo (unzipped) and an Ubuntu WSL2 shell. You have no GitHub credentials unless he says otherwise. He runs the phone; you write code and tell him exactly what to run and what output to paste back.
Read this file fully, then `docs/spes/HANDOFF.md` (hardware facts, measured values, memory map) and `docs/spes/BUILD_SETUP.md`.

> **Partly outdated since 2026-12-14.** Windows now runs from the internal storage and starts from our menu in `boot_b`, so "RAM boot
> only" (rule 2) and the state below describe the beginning. Current state: `HANDOFF.md` sections 12 and 13 and `ROADMAP.md`. Flashing,
> slot changes and partition changes still need Ahmed's OK each time.

## 0. Hard rules
1. **Never `git push`**, except to `github.com/ahmedhanbal/spes-woa`, which Ahmed allowed on 2026-12-13 for the driver builds (no force push without asking; commit with his Gmail address). Commit locally on `main`; hand changes over as patches/zip. Ahmed was explicit.
2. **RAM boot only:** `fastboot boot image.img`. Never `fastboot flash/erase`, never write partitions, never use the slot-switch / "AB-FIX" menu items (`AbSlot.c` writes GPT attributes on boot_a/boot_b). Backup first: `su -c sh spes_dump.sh --backup` on the phone.
3. Do not invent hardware facts. Label everything [measured] / [derived] / [unknown]. If a value needs measuring, give Ahmed the exact command and wait for output.
4. Don't re-share or commit raw dumps containing serial/CPUID (`sys/cmdline.txt`).
5. Keep files' line endings as they are. `tools/deploy/*.cmd|ps1` and `uefi/patches/mu-fat-fixes.patch` are **CRLF on purpose**; LF-converting the patch breaks it. Don't run dos2unix / autocrlf over the repo.
6. Ahmed likes short, command-oriented answers.

## 1. Goal and state
Port MakrSas/topaz-woa (Redmi Note 12 4G, SM6225 + same Adreno 610) to **spes** (Redmi Note 11, SM6225 "khaje", 4 GB, UFS, MAX77729 charger instead of bq25890). Repo = topaz-woa `display@e7131c0` renamed Topaz/tapas -> Spes/spes, plus spes memory map, MAX77729 OTG code and measured data. Original topaz docs: `docs/reference-topaz/`.

Done / working on hardware:
- Mu-Silicium UEFI for `spesPkg` builds and `fastboot boot`s to the UEFI menu. Display OK, volume/power buttons OK.

Update 2026-12-13 (details and register values: HANDOFF.md section 11):
- **Touch: works in the menu** (chip ID 0x54, confirmed by Ahmed on the phone). Cause was GPIO98 being an *egpio* pin. Same fix in `drivers/SpesTouch`, not built or run.
- **Windows PE ARM64 22621 boots from the SD card to a command window** (reported by Ahmed, 2026-12-13), with the topaz-derived DSDT. Card image: `tools/winpe/mkcard.sh`. Builds 26100 and later cannot boot: the CPU is ARMv8.0 (no `atomics` in /proc/cpuinfo [measured]).
- **Touch works in Windows PE** (SpesTouch v0.17, mouse mode; Ahmed typed on `osk.exe`, 2026-12-13). Windows PE lacks `mshidkmdf.inf`, which the inbox `hidvhf.inf` includes, so VHF devices do not install there; copying that file (as `mkcard.sh` does) was not enough, `drivers/SpesVhf` installed with `devcon update` is what fixed it [measured]. Both HID devices then run: touch screen and mouse. Only `TPZG0610` (GPU) and `ACPI\\SSDE` have no driver in PE. Real touch mode (without `C:\touch.mouse`) is untested on spes.
- **Windows test loop**: drivers are built by GitHub Actions on push (Ahmed allows pushing to `ahmedhanbal/spes-woa` only). Put the SpesTouch and SpesVhf artifacts in one folder, `DRIVERS=<folder> tools/winpe/mkcard.sh <ISO> boot.wim`, phone in OrangeFox, `tools/winpe/update_card.sh boot.wim <menu image>`. SpesTouch logs to ramoops; `tools/android/read_ramlog.sh` prints it from recovery or Android. `C:\toram.txt` is copied into that log.
- **Full Windows 11 Pro 22621 runs from a USB stick up to the desktop, with real touch** (Ahmed, 2026-12-13). Audio, Wi-Fi and GPU acceleration do not work: no drivers installed yet. Build it with `tools/winusb/build-usb.ps1`; the menu must be RAM-booted for every start. Setup needed: an EFI system partition type, a BCD marked as system store, no SpBcd step, and a user name different from the computer name. An interrupted specialize pass cannot be resumed, write the stick again.
- **USB sticks work in the UEFI** (`DISKS: 1`, 2026-12-13). It took an MCU restart after the PC is unplugged, the D+/D- switch, the boost following the Type-C state (`TypecPoll()`), and a UsbBusDxe fix. USB storage also works inside Windows PE with the inbox driver: `diskpart` lists the stick when it was attached in the menu (2026-12-13). Plugging it in after Windows started, and booting from USB, are untested; nothing in Windows controls the boost yet. Windows also lists the internal UFS.
- **Logs:** the menu writes `\spes-uefi.log` to the WINPE SD card; a crash in any driver is named on screen and in that log.
- **spes is Ahmed's main phone: never wipe or repartition it** (he declined). SD card, USB drives and RAM boots only.
- **You can test without Ahmed**: `SPES_AUTOTEST=1 uefi/build_spes_uefi.sh ...`, then `tools/android/uefi_selftest.sh <image> <log>` (fastboot boot, self-test, warm reset to Android, log read from ramoops over adb). Text menu item "Reboot to Android, keep log" does the same by hand; read it with `adb exec-out "su -c 'cat /sys/fs/pstore/console-ramoops-0'" | python tools/android/ramlog.py`.

Original description of the USB blocker (solved):
- **USB host not detected**: a Rufus "Windows to Go" stick on an OTG adapter does not appear as "USB Storage".

Not started: ACPI for Windows (DSDT from DT), Windows install/boot, GPU, battery (needs a MAX77729 gauge/charger driver rewrite of `drivers/SpesBattery`), Wi-Fi, modem, audio.

## 2. Environment setup (Ubuntu, WSL2)
Work inside the Linux filesystem (`~`), **not** `/mnt/c` (slow, breaks exec bits and line endings).
```sh
sudo apt update
sudo apt install -y git build-essential clang llvm lld nasm uuid-dev mono-devel gcc-aarch64-linux-gnu \
  python3 python3-pip python3-venv python3-pil gettext curl unzip zip android-sdk-libsparse-utils
mkdir -p ~/work && cd ~/work
unzip /mnt/c/Users/<you>/Downloads/spes-woa.zip          # -> ~/work/spes-woa  (has .git, branch main)
git clone --depth 1 https://android.googlesource.com/platform/system/tools/mkbootimg
export MKBOOTIMG_DIR=$HOME/work/mkbootimg
git clone https://github.com/Project-Silicium/Mu-Silicium.git
cd Mu-Silicium
git checkout be95643        # tested state; if it does not exist, skip and handle patch failures
git submodule update --init --recursive --depth 1 --jobs 8
python3 -m venv ~/venv-mu && . ~/venv-mu/bin/activate    # if pip says edk2-pytool-library not found, you need Python >= 3.10 (use python3.11)
pip install -r pip-requirements.txt
export CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu-
cd ~/work
./spes-woa/uefi/build_spes_uefi.sh ~/work/Mu-Silicium ~/work/spes-uefi.img RELEASE
```
`mkwinre.py` needs Pillow on the system python (`python3-pil`, installed above). The build script applies the patches in `uefi/patches/` idempotently, copies `SpesOtgDxe` and `SpesBootGraphicsLib` into `spesPkg`, swaps in `acpi/spes-DSDT-xhci.aml`, builds, then repacks to **boot header v4** (Xiaomi ABL ignores v1).
Known-good pins (from tapas): Mu-Silicium e5f9ec06, Mu_Basecore bb557081, Silicium-ACPI 9abca7f9, Binaries 203fb36b. Ahmed's last working build used Mu_Basecore bb557081.

**Flashing/booting from WSL2:** WSL2 cannot see USB devices by default. Copy the image to Windows (`cp ~/work/spes-uefi.img /mnt/c/Users/<you>/`) and have Ahmed run Windows `fastboot boot spes-uefi.img` (platform-tools), or set up `usbipd-win`. You cannot see the phone; he reports what happened.

## 3. Repo map
- `uefi/build_spes_uefi.sh`, `uefi/mu_v4pack.sh` build and repack.
- `uefi/SpesOtgDxe/` DXE app: menu, USB-OTG enable (MAX77729 path behind `SPES_CHG_MAX77729`), touch page (`WinRe.c`), I2C via GENI (`Geni*`), `AbSlot.c` (avoid).
- `uefi/patches/`: `mu-memorymap-spes.patch` (required; DXE heap moves to 0x63900000), `mu-fat-fixes.patch` (CRLF, targets Mu_Basecore), `mu-spesotg.diff`, `mu-spes-xhci.diff` (adds XhciPciEmulationDxe + XhciDxe to `DXE.inc` and `APRIORI.inc`; spes lacked them), `spes-dsdt-xhci.diff` (informational). `reference-tapas/` = topaz-only patches, don't apply.
- `drivers/Spes{Touch,Display,Backlight,Buttons,Battery,Cpu,Rpm,Gpu,GpuW,Wifi,Modem}` Windows drivers (touch.c = FocalTech).
- `tools/android/spes_dump.sh` (phone-side root dump), `tools/bcdsys_update_device_spes.sh` (still has **topaz's** disk GUIDs: spes sda GUID is `E685033C-8D8D-E39C-4054-C54BBA64D449`; must be adapted before use), `reference/max77729-linux/` (kernel driver for register semantics), `docs/spes/hw-snapshots/`.

## 4. Blocker A: touch (solved 2026-12-13; the L9 theory below was wrong)
Facts: FocalTech **FT5452** [measured] at I2C 0x38 on QUP SE2 `0x4A88000` (GPIO6 SDA / GPIO7 SCL, GCC CBCR 0x1F3A4, RCG 0x1F3A8, vote bit 12). IRQ GPIO80, RST GPIO86, **AVDD GPIO98 (TLMM_SOUTH)**, 1080x2400. Pins/clock registers cross-checked against the kernel's pinctrl: believed correct. `vcc_i2c-supply` = RPM LDO `pm6125_l9` 1.8 V: **suspected off** under UEFI (not verified).
Recent commits increased reset/init delays and enabled internal pull-ups. The touch page draws an overlay line: `TOUCH: ID=0x%02X ST=0x%X FW=0x%04X`. Decode `ST`: 0x3 = SE2 firmware not loaded as I2C; **0xE = NACK** (chip unpowered or in reset); 0x12 = bus stuck/arbitration; ID 0 = chip held in reset or read failed. Ask Ahmed for that line first.
If `ST=0xE`: the likely fix is enabling pm6125 L9 (and possibly the panel/touch rail) over SPMI/RPMh from the DXE, or checking the DT regulators for `vdd-supply`/`avdd`. Verify rails with Ahmed's phone DT in `docs/spes/hw-snapshots/` and `/sys/class/regulator` on Android (`su -c`).

## 5. Blocker B: USB host
Chain that must all be right: (1) **MAX77729 boost** on (CNFG_00 MODE 0xA) = VBUS out; (2) **CC/role**: USB-C is controlled by the MAX77729's own MCU at I2C 0x25 (opcode interface), not an rt1711h; role state left by ABL is unknown; (3) **DWC3 host** `ssusb@4e00000`: PHY/role switch; (4) **XHCI DXEs present** (now added by `mu-spes-xhci.diff`); (5) D+/D- mux (topaz drives GPIO66; spes equivalent not found, no fsa4480 on i2c-0).
MAX77729 charger is at I2C **0x69** on bus 0 (SE1 `0x4A84000`, GPIO4/5, CBCR 0x1F274, RCG 0x1F278, vote bit 11). Regs: B0 INT, B2 INT_OK, B3 DETAILS_00, B4 DETAILS_01, B7 CNFG_00 (MODE[3:0]; 5 = buck+charge, **A = boost+OTG**; WDTEN bit 4; BYP/WDT expiry shows CHG_DTLS 0xB), B9 CNFG_02 (OTG_ILIM bits 7:6, 3 = 1.5 A). OTG-on order implemented in `MaxOtgSet()`: B7=0x00, wait >=2 ms, B9 |= 0xC0, B7=0x0A. Boost generally refuses while external VBUS is present, so **the PC cable must be unplugged** when testing.
The menu has "Show log" and "USB: unplug PC, enable OTG now" (diag build). The latter prints `cnfg00 dtls00 int_ok dtls01`: `cnfg00=0A` and `int_ok` without CHGIN_OK means boost is up; if `cnfg00` reads back wrong, the PMIC MCU/WDT is overriding and you need the 0x25 MCU path. Next diagnostic ideas: dump MCU registers/opcodes via the kernel driver in `reference/max77729-linux/`, read DWC3 `GCTL`/`GUSB3PIPECTL` and host-mode registers from the DXE, compare with topaz `SpesOtgDxe` DWC3 setup.
Also untested: Rufus Windows To Go needs an **ARM64** image and `\EFI\BOOT\BOOTAA64.EFI` on the stick's ESP. Mu lists "USB Storage" only for USB device paths, and does not hardcode partitions/GUIDs, so Windows can load from any removable ESP.

## 6. Topaz-specific things that must be adapted for spes (known)
- `tools/bcdsys_update_device_spes.sh`: topaz disk/ESP/WIN GUIDs.
- Topaz boots Windows from carved partitions `win`/`esp`; spes has just `userdata` (sda16). Partitioning plan is undecided: do not touch until Ahmed approves and has backups.
- Modem/rmtfs code reads `modem_a`, `modemst1/2`, `fsc`, `fsg` (exist on spes). Do not write to them.
- Battery driver is for sm5602 + rt1711h; spes needs MAX77729 gauge 0x36 / charger 0x69 variant. Charge pump sc8551 at 0x65 (not needed for first boot).
- ACPI: no Android ACPI; build the spes DSDT from DT (`docs/spes/hw-snapshots/`, dump data). Check upstream `Silicium-ACPI` first.
- Memory map is valid for firmware `OS4.0.0.22.XPACNXM` / `CP2A.260605.016`; other firmware may move regions.

## 7. How to work
1. Make Ahmed paste: the `TOUCH:` overlay line, "Show log" output, the USB-OTG register line, and the first error lines of any failed build.
2. Make one small change per test, build, hand over `spes-uefi.img`, ask for the result. Keep patches under `uefi/patches/` or committed in `main`.
3. Commit locally with clear messages; at handoff give him a fresh zip of the repo (`zip -r spes-woa.zip spes-woa`) plus the output of `git log --oneline -10`.
4. Update `docs/spes/HANDOFF.md` / this file when facts change (add [measured] values with date).
5. If a failure leaves a black screen, he can recover with Vol-/Power into fastboot; since you only `fastboot boot`, a reboot restores Android.
