# Windows 11 on ARM for Redmi Note 11 (spes) — handoff

> This file lives in the `spes-woa` repo (`docs/spes/HANDOFF.md`). The repo is a copy of topaz-woa `display` (2026-10-04) with every file, directory and identifier renamed Topaz/tapas -> Spes/spes, plus the spes-specific work below. **Names say spes, hardware logic is still topaz** until ported (see README). Original topaz docs and logs are frozen unchanged in `docs/reference-topaz/`.

Owner: Ahmed (rooted spes, ROM/kernel developer). Goal: boot Windows 11 ARM64 on **Redmi Note 11 (spes, SM6225 / "khaje")** by adapting the working **Redmi Note 12 4G (topaz/tapas)** port at `github.com/MakrSas/topaz-woa`.
Date of this handoff: 2026-10-04. Nothing here has been run on hardware yet except the register reads and dumps listed as "measured".

Legend: **[measured]** = read from Ahmed's phone. **[derived]** = reasoned from code/DT, not verified on hardware. **[unknown]** = open.

---
## 1. Repos and what's in them

| Item | Where | Notes |
|---|---|---|
| topaz-woa (reference port) | `github.com/MakrSas/topaz-woa` | Branches: `main` (README snapshot, Oct 3), **`display` (newest, Oct 4, use as base)**, `gpuw-vsync` (Oct 4), `audio` (Oct 2, topaz sia8159 amp, not reusable on spes), `battery`, `usb-otg-host` (Oct 1, older). GitHub web pages are blocked for fetchers; `git clone` of github.com works from the sandbox. |
| Mu-Silicium (UEFI) | `github.com/Project-Silicium/Mu-Silicium` | Already has `Platforms/Xiaomi/spesPkg` and `tapasPkg`. spesPkg has XHCI DXEs and PILDxe commented out. |
| Ahmed's spes kernel | `github.com/ahmedhanbal/kernel_xiaomi_sm6225_spes`, branch `16.0-perf` | Max77729 drivers in `drivers/power/supply/maxim/` (Samsung-derived `max77729_charger.c`, `max77729_fuelgauge.c`). Register header: `include/linux/mfd/max77729-private.h`. |
| Running kernel on phone | `4.19.325-hanbal-gforce-susNext` | ROM is Android 17 base, build `CP2A.260605.016`, slot `_a`, firmware `OS4.0.0.22.XPACNXM`. |

topaz-woa `display` branch contains (what exists for topaz): Mu-Silicium build script `uefi/build_topaz_uefi.sh`, `uefi/mu_v4pack.sh` (boot header v4 repack; Xiaomi ABL ignores v1 images; has hardcoded `/home/makr/...` paths to edit), `uefi/patches/mu-memorymap-topaz.patch`, `uefi/TopazOtgDxe` (OTG boost + boot menu + WinRE entry; here: `uefi/SpesOtgDxe`), `drivers/` (touch, GPU stack, USB OTG, battery, buttons, CPU clocks, Wi-Fi, TopazRpm), `mesa-overlay`, `tools/topaz-boot.sh`, DSDT with GPU0 device. Windows 11 22621 reaches the desktop on topaz via `fastboot boot` of the UEFI image.

## 2. Phone facts [measured, from dump `spes_dump_20261004_164641`]

- SoC: `SM_DIVAR` family Snapdragon, machine/platform same as topaz (khaje); RAM 4 GB model (MemTotal 3,728,564 kB); UFS (`4804000.ufshc`).
- DRAM banks from DT `/memory`: `0x40000000 +0x3dd00000`, `0x80000000 +0x40000000`, `0xc0000000 +0x80000000` (about 3.96 GiB; hole `0x7dd00000-0x7fffffff`).
- Display: DSI video-mode panel, 1080x2400, 90/60 Hz. Cmdline has both `androidboot.lcmtype=dsi_panel_c3q_45_02_0c_fhdp_video_display` and `msm_drm.dsi_display0=qcom,mdss_dsi_panel_k7_38_0c_0b_fhdp_video:` (panel variants, to be understood). Continuous-splash framebuffer `0x5C000000` size `0xF00000` (same base as topaz).
- Same SoC-level peripheral addresses as topaz: TLMM, GCC, DWC3 `ssusb@4e00000`, MDSS `5e00000`, kgsl `5900000`, QUP I2C `4a84000` (SE1) and `4a88000` (SE2), SPI `4a80000`, debug UART `4a90000`, SPMI/pm6125.
- debugfs is NOT available on this kernel (no memblock/pinctrl/clk dumps). DT and `/proc/iomem` were captured instead.

## 3. Memory map (the key porting fix)

Upstream `spesPkg` puts the DXE heap at `0x60000000`. On this firmware `0x60000000` is `removed_region` (TZ apps, no-map, size `0x3900000`), so upstream spes would put its heap inside a reserved region. Same cause as topaz.

DT `/reserved-memory` [measured], no-map unless noted:
`hyp 0x45700000+0x600000`, `xbl_aop 0x45e00000+0x140000`, `sec_apps 0x45fff000+0x1000`, `smem 0x46000000+0x200000`, `cdsp_sec 0x46200000+0x1e00000`, `modem 0x4ab00000+0x6900000`, `pil_video 0x51400000+0x500000`, `wlan_msa 0x51900000+0x100000`, `cdsp 0x51a00000+0x1e00000`, `pil_adsp 0x53800000+0x2e00000`, `ipa_fw 0x56600000+0x10000`, `ipa_gsi 0x56610000+0x5000`, `gpu 0x56615000+0x2000` (the last seven are contiguous from `0x4ab00000` to `0x56617000`), `cont_splash 0x5c000000+0xf00000` (yes, not no-map), `dfps 0x5cf00000+0x100000`, ramoops `0x5d000000+0x400000`, **`removed_region 0x60000000+0x3900000`**.

Patch `uefi/patches/mu-memorymap-spes.patch` (applies cleanly to upstream Mu-Silicium; overlap-checked; NOT built or booted) changes `spesPkg/Library/MemoryMapLib/MemoryMapLib.c`:
- adds `XBL AOP 0x45E00000/0x140000`, `SecApps 0x45FFF000/0x1000`, `CDSP Secure 0x46200000/0x1E00000`
- `PIL Reserved 0x4AB00000`, size `0xA400000` -> `0xBB17000`
- adds `Removed/TZ Apps 0x60000000/0x3900000`
- moves `DXE Heap` from `0x60000000/0x3C00000` to `0x63900000/0x4500000` (topaz/tapas use the same heap address)
- unchanged upstream entries: HYP `0x45700000`, SMEM, `DBI 0x56700000`, `Sched 0x57100000`, Display `0x5C000000/0x1000000`, `LASTLOG 0x5D000000`, `FV 0x5F800000`, `ABOOT FV 0x5FA00000`, `UEFI FD 0x5FC00000`, `SEC Heap 0x5FF00000`.
- Do NOT apply topaz's `mu-memorymap-topaz.patch` to spes unchanged. Fallback if early hang: topaz reserved a wider `0x45D00000/0x300000` block for AOP+SecApps.
Valid only for firmware like `CP2A.260605.016`; a different ROM may move regions.

## 4. topaz vs spes hardware

| Block | topaz | spes |
|---|---|---|
| Touch | FocalTech FT5452 @0x38 on QUP SE2 `0x4A88000`, IRQ GPIO80, RST GPIO86, AVDD GPIO36 | same chip/bus/address; IRQ GPIO80 (`fts_ts` in `/proc/interrupts` [measured]), RST 86; **AVDD GPIO98 [measured from DT]**; display coords 1080x2400 (topaz raw range was 1349x2999). The DT `interrupts` property says 0x59 but the live IRQ is GPIO80; trust `/proc/interrupts`. |
| Charger / PD | bq25890-clone @0x6A + rt1711h @0x4E + fsa4480 @0x42 + ln8000 charge pump @0x51 + sm5602 gauge @0x71 | **MAX77729** (PMIC @0x66; charger @**0x69** [measured]; fuel gauge 0x36; USB-C/MUIC 0x25; LED/haptic 0x62) + **sc8551** charge pump @0x65, all on i2c-0 = QUP SE1 `0x4A84000` |
| Amps | sia8159 | aw87xxx at 0x58 and 0x5b |
| Same silicon | Adreno 610, CPU clocks, UFS, MDSS, DWC3, Wi-Fi (SoC-level addresses) | likely carries over [derived] |

## 5. MAX77729 charger (the main new work)

I2C: bus 0 (`4a84000.i2c`), 7-bit address **0x69** [measured: reading reg 0xB7 returned a valid value]. Register map from Ahmed's driver header:
`0xB0 INT`, `0xB1 INT_MASK`, `0xB2 INT_OK`, `0xB3 DETAILS_00`, `0xB4 DETAILS_01`, `0xB5 DETAILS_02`, `0xB6 (reads 0xFF, unimplemented)`, `0xB7 CNFG_00`, `0xB8 CNFG_01`, `0xB9 CNFG_02`, `0xBA CNFG_03`, `0xBB CNFG_04`, `0xBD CNFG_06` (WDTCLR = watchdog kick).
Bits used: CNFG_00 MODE[3:0] (0x5 = buck+charger, **0xA = boost + OTG, buck off**), WDTEN = bit 4. CNFG_02 OTG_ILIM bits 7:6 (3 = 1.5 A). INT_OK: bit7 AICL_OK, bit6 CHGIN_OK, bit5 WCIN_OK, bit4 CHG_OK. DETAILS_00: CHGIN_DTLS bits 6:5 (0 = invalid below UVLO, 1 = below BAT+, 2 = above OVLO, **3 = valid**). DETAILS_01: CHG_DTLS bits 3:0 (**0xB = watchdog expired**), BAT_DTLS bits 6:4.
Linux driver's OTG-on order: all off (mode 0 / UNO path via mode 4 with >=1 ms), set limit, then mode 0xA.

Two snapshots [measured], regs B0..BB:

| | B0 | B1 | B2 | B3 | B4 | B5 | B6 | B7 | B8 | B9 | BA | BB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| charger plugged | C0 | FA | DF | E0 | 31 | 00 | FF | **15** | F8 | DE | 82 | 1F |
| on battery | C0 | FA | 9F | 80 | 78 | 00 | FF | **05** | F8 | C0 | 87 | 1F |

Decode: plugged -> `CHGIN_OK=1`, `CHGIN_DTLS=3`, MODE=5, **WDTEN=1** (Android enables the watchdog only while charging). On battery -> `CHGIN_OK=0` (B2 bit 6 cleared), `CHGIN_DTLS=0`, MODE=5, WDTEN=0, `CHG_DTLS=8` (charger idle with no input; value not defined in the Linux driver, unverified), `BAT_DTLS=7` (not defined in the driver either, ignore). `CNFG_02` already has OTG_ILIM=3 (1.5 A) in both. Boost should run with CHGIN invalid (on battery); topaz's bq refused boost with external VBUS present, expect the same here [derived].

## 6. In-tree max77729 OTG change [derived, untested on hardware]

Already applied in `uefi/SpesOtgDxe/SpesOtgDxe.c` and `.inf` (the new helper passes a stub compile; the full EDK2 build was not run). Behind `#ifdef SPES_CHG_MAX77729`, enabled via `[BuildOptions]` in `SpesOtgDxe.inf`. Original topaz behaviour (bq25890/rt1711h) remains in the `#else` branches:
- `MaxOtgSet(On)`: write `0xB7=0x00` (all off, WDTEN=0), wait 2 ms, `0xB9 |= 0xC0`, write `0xB7=0x0A`.
- On entry it dumps `0xB0..0xBB`, enables OTG, waits 100 ms, logs `cnfg00` (want 0x0A), `dtls00`, `int_ok`, `dtls01`.
- The power-off menu path drops OTG (`MaxOtgSet(FALSE)`) before `SYSTEM_OFF` so the PMIC doesn't see VBUS and power back on.
- The bq25890/rt1711h dumps and writes are skipped (those addresses don't exist on spes).
- Untouched: the QUP SE1 I2C setup on GPIO4/5 (SoC-level pin muxing, expected the same on spes) and the DWC3 host path.

## 7. Open questions / unknowns

1. **USB-C CC / role.** On spes the Type-C controller is the MAX77729's own MCU (0x25, opcode interface), not an rt1711h. A hub only powers up if CC presents a host. State left by ABL is unknown. May need MCU opcodes or DRP handling; read Ahmed's `max77729_usbc` code in the kernel tree.
2. **D+/D- mux.** Topaz drives GPIO66 as a USB switch. spes equivalent not found yet (look in DT for `usb_switch`/`fsa` style nodes; fsa4480 is not listed on spes i2c-0).
3. **Fuel gauge / battery reporting in Windows.** `TopazBattery` is built for sm5602 (@0x71) and rt1711h; spes needs a max77729 gauge (0x36) and charger (0x69) variant. Largest rewrite.
4. **sc8551 charge pump** (0x65) replaces ln8000 for fast charge; not needed for first boot.
5. **Panel variant** (c3q vs k7 strings in cmdline) and whether the continuous-splash framebuffer survives into UEFI without panel init (topaz does this).
6. **ACPI/DSDT.** Android has no ACPI. Build/patch the spes DSDT from `dt/dt_text.txt`, `hw/bus_platform.txt`, i2c lists. Check upstream `Silicium-ACPI` for an existing spes DSDT first. Touch node needs AVDD GPIO98.
7. **Wi-Fi/modem/audio** untouched; modem (PIL) DXE is commented out upstream on spes.

## 8. Suggested order

1. Build Mu-Silicium UEFI for `spesPkg` with `mu-memorymap-spes.patch` only (XHCI/PIL still off): goal = UEFI menu on the panel, via `fastboot boot` of the v4-repacked image (`mu_v4pack.sh`, fix paths). Have a way to read logs (ramoops at `0x5d000000`, serial on `0x4a90000`).
2. Use `SpesOtgDxe` (in-tree; max77729 variant is on by default); test on battery with an OTG hub; read the `max77729` log lines (want `cnfg00=0a`).
3. Re-enable XHCI DXEs; check hub/keyboard enumeration. Port the touch DXE (AVDD GPIO98, 1080x2400).
4. Boot Windows install/WinRE following topaz-woa docs (`WINDOWS_USB_AND_INSTALL.md`, slot-warning doc); then GPU, then battery.
5. Back up `modemst1/modemst2/fsg/persist` and the partition table first (`spes_dump.sh --backup`) before changing any partitions.

## 9. Tools and files

- `spes_dump.sh` (POSIX sh, root): `su -c sh /sdcard/Download/spes_dump.sh [--fw] [--backup] [--all]`. Collects DT, iomem, partitions, buses, power/display/touch info, redacted dmesg. Known issue: `dt/dt_text.txt` shows string properties as hex under toybox. The `--backup` tarball contains IMEI/calibration: keep private.
- I2C probing: `i2ctransfer -f -y 0 w1@0x69 0xB7 r1` (bus 0, addr 0x69, reg 0xB7). `-f` forces access to a driver-bound address, so avoid writes from Android while its driver runs.
- Repo paths: dump script `tools/android/spes_dump.sh`; captured data `docs/spes/hw-snapshots/`; Linux max77729 reference code `reference/max77729-linux/`; memory-map patch `uefi/patches/mu-memorymap-spes.patch`; Mu patch for the OTG DXE `uefi/patches/mu-spesotg.diff` (both dry-run applied to upstream Mu-Silicium `spesPkg`).

## 10. Caveats

- The uploaded dump tarball contains the device serial number and CPUID in `sys/cmdline.txt` (the first script version didn't redact it). Fixed in the current `spes_dump.sh`; don't re-share that tarball unredacted.
- Everything in sections 3 and 6 is unbuilt and unflashed. Treat the first flash as an experiment: use `fastboot boot` (RAM only), never write partitions until UEFI boots reliably.
- Facts in the topaz-woa and Mu-Silicium repos were read from the clones on 2026-10-04; they change frequently, so re-check the `display` branch before starting.

## 11. Update 2026-12-13 (measured on the phone over adb)

Phone state: kernel `4.19.325-hanbal-gforce-suNextNF`, `ro.build.version.incremental` = `OS3.0.3.0.VLCCNXM` (the October dump was `OS4.0.0.22.XPACNXM`), slot `_a`.

- **[measured]** Every `/reserved-memory` region is unchanged against section 3, so `mu-memorymap-spes.patch` still fits.
- **[measured]** Touch chip is **FT5452** (`0xA3`=0x54, `0x9F`=0x52, driver "IC ID:0x5452"), firmware 0x17: same as topaz, not FT3418.
- **[measured]** `pm6125_l9` (touch `vcc_i2c`) is on under Android at 1.8 V. Its state under UEFI is still unknown.
- **[derived, from `pinctrl-khaje.c` / `gcc-khaje.c`]** Pins 4-7, 66, 80, 86 are TLMM WEST, 98 and 105 SOUTH; SE1/SE2 clock offsets in `gSpesSe1/2` are right. MAX77729 IRQ is GPIO105.
- **[measured]** Type-C MCU at 0x25 answers: HW rev 0x1A, FW rev 0x02; `CC_STATUS0` (0x0A) = 0x71 with a PC attached. Bits 2:0 = CC state: 0 none, 1 sink, 2 source.
- **[derived, from the Linux driver]** Linux turns the boost on only when the MCU reports `source`, and off on detach. Opcode 0x54 data 0 turns the MCU's own "auto VBUS" off.
- **[measured]** The spes and tapas USB DXE binaries (UsbConfigDxe, UsbPwrCtrlDxe, UsbfnDwc3Dxe, UsbDeviceDxe, UsbMsdDxe) are byte-identical, and both phones are platform type 0x22 (spes board-id 0x20022), so the host-role patch in `UsbConfigDxe.patched.efi` applies to spes as well.
- **[measured, root cause of the dead touch]** GPIO98 (touch AVDD) is an *egpio* pin: CTL reads `0x801`, bit 11 = `egpio_present`. Until bit 12 (`egpio_enable`) is set the output is not driven, the chip has no power and NACKs. Linux does this in `msm_pinmux_set_mux()`; topaz used GPIO36, which is not egpio. GPIO105 is egpio too.
- **[measured]** With bit 12 set: NACK for about 20 ms after reset, then ID `0xEF` (firmware starting), then `0x54` after about 140 ms. SDA/SCL idle high without our pull-ups, so L9 (1.8 V) is on under UEFI.
- **[derived]** spes touch raw coordinates are panel pixels (1080x2400); topaz's 1.25x scale does not apply.
- **[measured]** USB in UEFI at ReadyToBoot: GDSC and clocks on, GCTL=`0x00101004` (PRTCAP = host), USBCMD=1, PORTSC1/2=`0x2A0` (powered, RxDetect), one XHCI controller bound. No device has been enumerated yet.
- **[measured]** Linux closes the MAX77729 D+/D- switch for an OTG device with MCU opcode 0x06 data 0x09 (`com_to_usb_ap()`, seen in the phone's dmesg). The UEFI now does the same (`MaxUsbSwitch()`). With the older image Ahmed saw `DISKS: 0` for a stick that works in Android. The new image is not tested with a stick yet.
- **[measured]** As ABL leaves it, the Type-C MCU (0x25) reports CC state 0 with an OTG adapter attached. After an MCU restart (write 0x0F to 0x80, back in 500 ms) it reports source (`CC_STATUS0` = 0x4A / 0x8A) and the boost and data switch work. CCCTRL1 is 0x1F before and after, so the role bits are not the cause.
- **[measured]** Same stick in Android: CC 0x8A or 0x4A depending on the plug direction, CNFG_00 = 0x1A, enumerates at high speed.
- **[measured]** UsbBusDxe crashed on a USB 3 stick at USB 2 speed (`UsbRootHubResetPort` uses `DevDesc` that the retry path of `UsbEnumerateNewDev` just freed). Fixed by `uefi/patches/mu-usb-ss-retry.patch`: the menu shows `DISKS: 1` for the SanDisk stick (2026-12-13).
- **[measured]** ABL leaves the charger config locked: `0xBD`=0x61 under UEFI (CHGPROT bits 3:2 = 0), 0x6C in Android. `MaxOtgSet()` unlocks it before writing the OTG current limit.
- **[measured]** The reset after the self-test is a PMIC hard reset (PS_HOLD, cold boot), so DRAM bits decay and the ramoops log is sometimes lost completely: 3 runs read back, the next 4 did not, also with the image that had worked. Cause not proven (an SD card was inserted around then).
- **[measured]** An SD card in the phone is `mmc0`, SDHC2 `0x4784000`, card detect GPIO88. `SdccDxe` binds it: the menu shows 14910 MB and 7 disks, and Windows boots from a FAT32 partition on it (exFAT is not readable). There is no Windows driver for the card yet, so Windows PE runs from RAM.
- **[derived]** GPIO66 is not a USB switch on spes: the DT uses it for the cameras. Do not drive it.
- **[measured]** ramoops: `0x5D000000` size 0x400000, record 0x80000, console 0x100000, pmsg 0x200000, no ftrace, no ECC. Console zone = `0x5D100000`.
- `github.com/ahmedhanbal/kernel_xiaomi_sm6225_spes` returns 404 now; `github.com/ahmedhanbal/misdm680-spes` (branch `spes-r-oss`) has the same drivers.

## 12. Windows on the internal storage: facts found on 2026-12-13/14 [measured unless noted]

Addresses that differ from topaz and bite (both are ADSP memory on spes):
- GPU zap shader: `gpu_region` 0x56615000 (topaz 0x55B15000). With the topaz address the GPU driver locks part of the ADSP carveout,
  PAS mem_setup for the ADSP returns an error, and writing the segments anyway hangs a core (bugcheck 0x101).
- IPA firmware: 0x56600000 (topaz 0x55B00000). ADSP carveout: 0x53800000 + 0x2E00000 (topaz 0x2300000).

Sound:
- ADSP firmware ADSP.VT.5.4.3 is Elite (APR on GLINK `apr_audio_svc`: AFE, ADM, ASM), not AudioReach. Its replies have a header of
  8 words, not 5: take the length from bits 7:4 of the first word.
- Playback: AFE power vote for block 4 and TX core clocks 0x30C/0x30D, AFE port 0xB032 (RX_CODEC_DMA_RX_1), ASM pull-mode stream,
  ADM open v8, matrix map, run. Upper address half = 1 (SMMU stream id offset of SID 0x1C1).
- Codec WCD937x, AUX output -> amp aw87559 at 0x58 (bottom speaker). EAR output -> amp 0x5B (top speaker). Chip id 0x5A.
- Stereo as on Android: left -> RX INT0 -> SoundWire port 1 (second data lane) -> EAR -> top, right -> INT2 -> port 4 -> AUX -> bottom.
  The amp profiles for both differ only in register 0x07 (0x83 top, 0x8B bottom); Android shows the same values while playing.
- The EAR PA must be switched on while its port already carries data. Switched on over an idle port it was silent with every
  register reading back right; data first, PA second, amp last works. The PDM watchdog of that path (0x3465) is left off; it is the
  suspected reason [derived], switching it on in the right order has not been tried.
- Do not cut SoundWire ports or the modulators while an amp is on: loud bursts.
- Amp resets: GPIO106 (0x58) is an egpio pin, bit 12 of TLMM CTL must be set; GPIO35 (0x5B).
- PM6125 L14 (codec buck, 1.8 V) is off until the RPM is asked: SpesRpm with `C:\spes\rpm.on` and `C:\spes\rpm.l14`.
- `\BaseNamedObjects` does not exist yet when boot-time drivers start, `\KernelObjects` does.

Wi-Fi and modem:
- Without the IPA data path the cellular radio must stay off: after LTE registration the modem asserts and takes Wi-Fi with it.
- The modem and the ADSP start once per boot; a driver update needs a restart.
- Access points in "n only" mode refuse legacy stations with status 18.

Storage and boot:
- Shrinking userdata: the kernel ioctl works, but vold grows the file system again at the next start unless the partition ends where
  the file system ends. Leftover SIT journal entries can make it unmountable: test with a read-only mount first. All steps: `tools/winufs/shrink-userdata.sh`.
- A BCD made for a mounted VHDX names the file on the PC; keep only the partition and disk GUIDs.
- Slots: ABL switches by itself when the active slot is unbootable and the other one is successful and not unbootable. Never flip
  only the active bit. `bootctl set-active-boot-slot 1` in Android or OrangeFox selects our menu in `boot_b`.
- With the GPU driver installed but `C:\spes\umd.enable` missing, dwm.exe crash-loops: black screen with only the cursor.

## 13. Microphone [measured 2026-12-14, `tools/audio/mictest.cs`]

- Main microphone as in mixer_paths.xml "voice-rec-mic": AMIC1 -> ADC1 -> SoundWire VA/TX master port 1 (slave port 0, interval 3,
  offset 1) -> SWR_MIC0 -> TX macro DEC0 -> AFE port 0xB037 (TX_CODEC_DMA_TX_3), channel mask 1.
- Second microphone (SpesSpeaker v1.8.1, as in mixer_paths.xml "handset-dmic-endfire"): AMIC3 (top) -> MICBIAS3 (0x3071=0xFA,
  0x3072=0x01, 0x3025=0x62 = 2.7 V) -> ADC2 MUX INP3 (0x3127=0x80) -> ADC2 (0x300F=0x94, 30 dB) -> VA_SWR master port 2 / slave
  port 1 -> SWR_MIC4 -> TX macro DEC1 (0x10C=1, 0x108=5, 0x480/0x484/0x48C/0x498) -> AFE port 0xB037 with 2 channels (dw[0]=1 minor
  version, dw[3]=2 | (3<<16) for DEC0+DEC1). `mic.c` captures 2-ch interleaved `[AMIC1, AMIC3]` from the DSP ring and runs a 48-tap
  fixed-point NLMS adaptive noise canceller (24-sample primary delay for 360-degree acoustic coverage + near-field speech guard
  freezing adaptation when `envD > 1.25 * envX`), outputting clean 48 kHz mono to Windows (~13-15 dB measured background reduction).
- DSP: the mirror image of playback. ASM push mode open 0x10DDA (flag 1 << 29) writes into our ring, ADM open with mode 2 (live
  record), matrix map with matrix id 1 (TX).
- Bolero 2.1 only: VA_TOP_CSR_SWR_MIC_CTL0..2 (0x0A7300D0/D4/D8) mask 0xEE must be 0xCC. With the reset value 0xEE every sample is 0
  while the DSP, the DMA and all registers look right. The kernel does this in va_macro_init.
- In TX_PATH_SEC2 (0x418) bit 0 must be set, otherwise the decimator output is held at 0.
- Windows endpoint: SpesSpeaker v1.4, `mic.c` (ACX capture circuit "Microphone0"). ADC gain 30 dB plus 12 dB digital by default; the
  Windows level slider covers -30..+24 dB. Very loud sounds reach full scale at the default.
- VA SoundWire bank switching (SpesSpeaker v1.6): `MicCodec` must program VA_SWR in the inactive bank (`(VA_SWR+0x104C & 1) ^ 1`)
  and broadcast a bank switch (`0x60 + 0x10*bank`) on both start and stop; writing into the active bank caused intermittent silent
  recordings in Sound Recorder. `MicGetCapturePacket` must also return `STATUS_DEVICE_NOT_READY` until the first packet is ready.

## 14. Headphone jack and wired headset mic [measured 2026-12-14, SpesSpeaker v1.5 / v1.7.3]

- `fsa4480@42` is disabled in `spes.dts`; the 3.5 mm jack is wired directly to WCD937x (`EFUSE_REG_16` 0x34C0 = 0x01).
- Playback path: AFE port 0xB032 channels RX2/RX3 -> RX macro INT0 (left) and INT1 (right), `CLSH_DSM_OUT`, `CLSH_HPH_V_PA` 0x1C,
  `COMP_LUT` bypass 0x80 -> SoundWire RX master port 1 / slave port 0 with `ch_mask = 3` (HPH_L + HPH_R, lane 1; speaker mode keeps
  INT1 off on ch 1 so no bank switch is needed) -> WCD937x CLS_AB (`ANA_HPH` 0x3009: RDAC 0x3C -> PA 0xFC), manual 0 dB analog gain
  (`HPH_L_EN`/`HPH_R_EN` 0xA0), digital volume via `RX0`/`RX1_VOL_CTL`. Data flows (INT0/INT1 clocked muted 0x34) before HPH PA enable;
  external speaker amps and EAR PA are off during headphone playback and restored when switching back to speakers.
- Mechanical plug detection (MBHC, `qcom,msm-mbhc-hphl-swh = 1`, `gnd-swh = 1`): `0x31B1=0x08` (2 uA pull-up), `0x3121=0x01` (moisture
  off), `0x3014=0xBD`, `0x3122=0xE6` (96 ms debounce), `0x3015=0x09` (MBHC bias), `0x3120=0x82` (MBHC clk). `WCD937X_ANA_MBHC_RESULT_3`
  (0x3019) bit 4 (`SWCH_LEVEL_REMOVE`) reads `0` when plugged and `1` (0x10) when unplugged.
- Wired headset inline microphone (`AMIC2`, SpesSpeaker v1.7): `MICBIAS2` (`0x306E=0xFA`, `0x306F=0x00`, `0x3023=0x62` 2.7 V) ->
  `ADC2` MUX `INP2` (`0x3127=0x00`, bit 7=0; `INP3` is bit 7=1) -> `ADC2` (`0x300F=0x94`, 30 dB gain with bit 5 `TX_CH_HOLD` cleared;
  `0x300E=0xA0` keeps `TX_CH1_PWR` normal) -> VA SoundWire master port 2 (`0x1224+mo=0x01000203`) / slave port 1 (`0x222+so=3`,
  `0x224+so=2`, `0x225+so=0`, `0x228+so=0`, `0x220+so=1`) -> `SWR_MIC4` (`TX_MACRO+0x100=5`) -> `DEC0` -> AFE port 0xB037.
  `0x3019` stays `0x00` reliably while `MICBIAS2` is on.
- Windows endpoints: SpesSpeaker adds ACX render circuit `"Headphone0"` (`KSNODETYPE_HEADPHONES`, `AcxConnType3Point5mm`,
  `AcxPortConnJack`, `AcxJackConfigJackDetection`) and ACX capture circuit `"HeadsetMic0"` (`KSNODETYPE_HEADSET_MICROPHONE`), both
  polled every 250 ms and notified via `AcxJackChangeStateNotification`. Windows automatically switches playback and recording
  between built-in speakers/mic and wired headset on plug/unplug with independent volume levels.

## 15. GPU clocks and RPM votes [measured 2026-12-14, SpesRpm v0.9 + SpesGpuW v0.46]

- Stock `spes.dts` `gpu-opp-table` / `gpucc-khaje.c` OPPs (never 1260 MHz, which is topaz-only):
  - 320 MHz (`0x40` LOW_SVS), 465 MHz (`0x80` SVS), 600 MHz (`0xc0` SVS_L1),
  - 785 MHz (`0x100` NOM, `gpu_cc_pll0` L=41 alpha=0xE2AA),
  - 1025 MHz (`0x180` TURBO, `gpu_cc_pll0` L=53 alpha=0x62AA),
  - 1114.8 MHz (`0x1a0` TURBO_L1, `gpu_cc_pll0` L=58 alpha=0x1000).
- `SpesRpm` (`C:\spes\rpm.gpu`) matches `spes.dts` `pm6125_s3_level` (`rwcx` id 0, `0x1a0` TURBO_L1, active + sleep) and DDR bus
  vote (`clk2` id 0 = 3125732 kHz, clamped by RPM to top DDR level). Both acked cleanly on boot (`SpesRpm.log`).
- Verified step by step on hardware: 785 MHz (up to 38 fps shown, 0 overruns/faults) and **1025 MHz** (up to 55 fps shown, 0
  overruns/faults, `zap auth_and_reset: 0/0`). Running daily at `C:\spes\gpu.mhz = 1025` with `C:\spes\rpm.gpu`.
- Screen-off / wake (`SpesGpuW` v0.46 `DispSetVisibility` -> `BlPanel` DCS `0x51 = 0`, `tools/winboot/powerlock.cs`): short power
  press locks Windows and sends `SC_MONITORPOWER=2`, turning the OLED completely dark (`panel off (backlight 0x000): done`);
  wakes cleanly with the power button (touch does not wake it) to the Lock Screen and restores user brightness (`panel on` +
  `brightness X%`) without hitting `0x14F`. Idle display-off set to 2 min battery / 5 min AC (`powercfg /change monitor-timeout-dc 2` / `-ac 5`).

## 16. Sensors Hub, auto-brightness, and rotation [measured 2026-12-14, SpesAudio v0.13 + SpesGpuW v0.47.1]

- All physical sensors on `spes` are on the ADSP/SSC (none on APPS `i2c@4a80000..4a90000` in `spes.dts`).
- `SpesAudio` v0.12/v0.13 exposes `IOCTL_TAUDIO_QRTR_LIST/SEND/RECV` (QRTR service `0x190` `sns-client`, ADSP node 5 port `0x0f`) and
  `IOCTL_TAUDIO_FASTRPC_SEND/RECV` (`0x80B`/`0x80C`) over GLINK channel `fastrpcglink-apps-dsp`, plus `MemoryFence()` around
  `IOCTL_TAUDIO_BUF` shared DMA reads/writes.
- Native ADSP `sensor_pd` bring-up (`tools/sensors/sscrpcd.cs`, scheduled task `SpesSscrpcd` at `ONSTART` as `SYSTEM`):
  - Maps apps SMMU (`0x0C600000`, `IDR1=0x50000030` -> `npage=64`, CB0 at `+0x40000`) SID `0x1C3` (`compute-cb@3`, `reg=<3>` from
    `spes.dts` / `sm6115.dtsi`) to an identity CB (`SMR7`/`CB6`), allocates a 256 KB contiguous WC DMA buffer (`dma = (3ULL << 32) | pa`),
    attaches to `SENSORS_PD` (`pd=2`) via `FASTRPC_INIT_ATTACH`, registers `adsp_default_listener`, and serves `remotectl` + `apps_std`
    (`fopen`, `fopen_with_env`, `fread`, `fwrite`, `fclose`, `fseek`, `ftell`, `flen`, `fflush`, `fgets`, `fsync`, `fremove`, `opendir`,
    `readdir`, `closedir`, `mkdir`, `stat` [method 31], `frename` [method 33], `getenv`) from `C:\spes\sensors\`.
  - `C:\spes\sensors\` holds sensor configs/registry from the phone's `/vendor/etc/sensors/`, `libsns_*.so` from `/vendor/lib/rfsa/adsp/`,
    `soc0/*` (`soc_id=518`, `hw_platform=IDP`), and `ro.boot.lcmtype` (`dsi_panel_c3q_45_02_0c_fhdp_video_display`).
  - `sns_registry` parses all 71 configs and probes 10 live calibrated (`ACCURACY_HIGH`, `st=3`) sensors inside the ADSP:
    - `accel`: `e8118510b84e37ce:424d9ff8d50e42b6` (`[0.077, -0.287, 9.771]` m/s^2 flat)
    - `gyro`: `e8118510b84e3a76:424d9ff8d50e42b6` (`[-0.003, 0.001, 0.001]` rad/s)
    - `mag`: `a54dcf30ec041e0f:ebd5604d09d379bc` (`[-23.70, -0.60, 5.10]` uT)
    - `ambient_light`: `e9113fb7147aee96:e4ccdbe22a2aa3a2` (`16.9-17.9` lux indoor)
    - Fused/virtual: `gravity`, `device_orient`, `rotv`, `game_rv`, `tilt`, `sar`. (`spes` has no dedicated IR proximity diode; stock
      Android uses ultrasonic virtual proximity.)
- Auto-brightness + auto-rotate daemon (`tools/sensors/spessensors.cs`, scheduled task `SpesSensors` at `ONLOGON` in interactive Session 1):
  - Shares `SpesAudio`'s single global QRTR RX ring (`mQRx`) for both sensors:
    - `ambient_light` on-change (`msg_id=514`) -> EMA smoothing + logarithmic AMOLED curve `5 + 28*log10(1 + lux*1.2)` -> smooth WMI
      `WmiMonitorBrightnessMethods` ramp, preserving manual slider bias; toggled via `C:\spes\autobright.off` (`Auto Brightness.lnk`).
    - `accel` (`msg_id=513`, 25 Hz min ODR, 10-sample ~400 ms debounce, `|az| < 7.5` flat-on-desk guard) -> Win32 CCD API
      (`QueryDisplayConfig` / `SetDisplayConfig`; legacy `ChangeDisplaySettingsEx` fails with `DISP_CHANGE_BADMODE` because only the native
      `1080x2400` source mode is listed); stops `accel` stream (`msg_id=10`) when `C:\spes\autorotate.off` is set (`Auto Rotate.lnk`).
- WDDM 1.3 display rotation (`SpesGpuW` v0.47.1):
  - Advertises `Rotate90`/`Rotate180`/`Rotate270` in `DispEnumCofuncModality`, `DriverRotation=1` in `TgQueryVidPnHWCapability`, tracks
    active path rotation in `DispCommitVidPn`/`DispUpdateActivePath`, reports `(D3DDDI_ROTATION)DispGetRotation()` for primaries in
    `TgDescribeAllocation` (critical: returning `IDENTITY` while rotated causes DWM to reject every primary and exhaust contiguous RAM),
    and implements bounds-checked rotated Present `Blt` (CDD `Flags.Rotate`) + rotated scanout fallback.
  - Verified live in portrait (`rot 1`) and landscape (`rot 4`) at 55-60 fps zero-copy direct scanout, 0 overruns, 0 faults.

## 17. Bluetooth [measured 2026-12-14, SpesBt v0.5]

- Hardware (`spes.dts` `/soc/bt_wcn3990` + `/soc/qcom,qup_uart@4a8c000`, `pinctrl-khaje.c`, `gcc-khaje.c`, `spes-stock_defconfig`):
  - Actual silicon responds to `EDL_PATCH_VER_REQ_CMD` (`0xFC00` `0x19`) with `Product=0x0000000F`, `Patch=0x0001`, `ROM=0x0103`,
    `SoC=0x40070130` (`rom_ver=0x13`) -> **Qualcomm WCN3950** ("Comanche"), loading `cmbtfw13.tlv` (9,963 B, `dmode=3`, 41 segs) and
    `cmnv13.bin` (1,547 B, merged `type=4` container with `type=2` NVM sub-TLV, 7 segs) extracted read-only from the phone's
    `bluetooth_a` FAT16 partition (`\\.\PhysicalDrive4` LBA `47366..47621`) into `C:\spes\fw\bt\`.
  - Interface: 4-wire QUP0 SE3 GENI HS-UART at `0x04A8C000` (`fw_rev=0x0204`, `proto=2` UART, 16-word TX/RX FIFOs), `TLMM_TILE_EAST`
    GPIOs 8 (CTS), 9 (RTS), 10 (TX), 11 (RX) at `func=1` (`qup3`), plus `GPIO 87` (`bt-sw-ctrl`, input, reads `1`).
  - Clocks: `GCC_APCS_VOTE_REG` `0x7900C` bit 13, `CBCR` `0x1F4D4`, `RCG` `0x1F4D8` (`dfsr=0x8020`, `dfs=0` manual M/N/D:
    `GPLL0_OUT_EVEN` 300 MHz -> 7.3728 MHz for 2400/115200 baud and 48 MHz for 3 Mbps). `CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING=y` in
    `spes-stock_defconfig` -> **16x oversampling** (`div=192` at 2400, `div=4` at 115200, `div=1` at 3 Mbps).
  - Power: PM6125 `L9` (`0x4800`, 1.800 V), `L16` (`0x4F00`, 1.800 V), `L17` (`0x5000`, 1.304 V), `L23` (`0x5600`, 3.312 V) all read
    `en=0x80 st=0x87` (already kept on by WCSS/Wi-Fi; no `SpesRpm` change needed).
- `drivers/SpesBt` (root-enumerated KMDF BTHX transport `Root\SpesBt`):
  - Sends 2400 baud power-off pulse `0xC0`, 115200 baud power-on pulse `0xFC`, reads SoC version, switches to 3 Mbps (`0xFC48` code `14`),
    downloads `cmbtfw13.tlv` + `cmnv13.bin` (patching TAG 2 BD_ADDR `02:53:50:45:53:12`, TAG 17 `data[1]=14` for WCN3950 + IBS bit off,
    TAG 27 deep sleep off), sends `QCA_DISABLE_LOGGING` (`0xFC17` `{0x14, 0x00}`), and runs `HCI_RESET`.
  - Exposes static child PDO `SpesBt\UART_H4` with CompatibleID `MS_BTHX_BTHMINI` so Windows' inbox `bthmini.sys` + `bthport.sys` stack
    attaches automatically (`Bluetooth Radio`, `Microsoft Bluetooth Enumerator`, `Bluetooth LE Enumerator`, `RFCOMM`, `PAN`).
  - Critical details learned:
    - All BTHX WDF queues MUST set `PowerManaged = WdfFalse` (matching Microsoft `serialhcibus` `pdo.c`), because `BthMini` sends
      `IOCTL_BTHX_GET_VERSION` / `QUERY_CAPABILITIES` *before* entering D0 (otherwise PnP StartDevice deadlocks).
    - GENI RX FIFO polling MUST check `SE_GENI_S_IRQ_STATUS` for `S_RX_FIFO_WATERMARK_EN | S_RX_FIFO_LAST_EN` and clear those bits BEFORE
      reading `SE_GENI_RX_FIFO_STATUS` (matching `qcom_geni_serial.c`), otherwise partial words read unlatched `0x00` padding bytes and
      desync H4.
  - Verified live: Classic + BLE scanning (`OPPO A12` + 600+ BLE advertisements, 0 errors/stray bytes), pairing/connecting to Windows PC,
    and OBEX Bluetooth File Transfer (`fsquirt.exe`) received cleanly on the phone.
- **Restart hang and bugcheck 0x9F [measured 2026-12-22, kernel dump]:** the power IRP was held by `BthMini` above `SpesBt`, while
  `BTHport` waited for the events of HCI commands the chip no longer answered (56 commands, 34 events). `SpesBt` v0.8 answers such
  commands itself ("Hardware Failure" after 3 s, at once when the system shuts down). Three restarts in a row without a hang.
- **Chip died after about 30 s [measured 2026-12-22]:** its rails L16, L17 and L23 are off when `SpesBt` starts, and L16/L17 go off
  again 4 s after the modem starts: only the modem voted for them. `SpesRpm` v0.11 votes for L9, L16, L17 and L23 and sets
  `State\BtRails`; `SpesBt` v0.9 waits for that. No stray bytes and no unanswered commands since.
- The phone has no clock while it restarts: Windows goes on from the last saved time, so event log times say nothing about how
  long a restart took. Time it from another PC.


## 18. Standard Windows Paths & Registry Configuration [measured 2026-12-16]

- All legacy `C:\spes\*` flag files and firmware directories were migrated to standard Windows locations (`drivers/spes_cfg.h`):
  - **Firmware**: `C:\Windows\System32\drivers\spes\fw\{image,bt,gpu}\` (`SPES_FW_ROOT`)
  - **Sensor configs & ADSP libs**: `C:\ProgramData\spes\sensors\`
  - **Driver logs**: `C:\Windows\Logs\spes\*.log` (`SPES_LOG_PATH(...)`)
  - **User tools**: `C:\Program Files\Spes\Tools\`
  - **Driver settings**: `HKLM\SYSTEM\CurrentControlSet\Services\<Driver>\Parameters` (e.g., `SpesWifi\Parameters\Apn`, `IpaEnable`, `SimEnable`, `DataEnable`, `BootGuard`, `SpesGpuW\Parameters\GpuMhz`, `SpesSensors` auto-brightness / auto-rotate registry toggles).

## 19. 4G LTE Mobile Data [measured 2026-12-16, SpesWifi v0.32 + SpesWwan v0.4]

- **IPA v4.2 / GSI v4.0 data plane (`drivers/SpesModem/ipa.c`, `wwan.c`)**:
  - Hardware (`spes.dts`): IPA `0x01E00000`, GSI `0x01E04000`, `SHARED_MEM_SIZE = 0x415` (8,360 B), `FLAVOR_0 = 0x08090811`, `GSI HW_PARAM_2 = 0xe4046b59`.
  - Allocates SMEM item `497`, configures IPA hw/resource groups, allocates a single contiguous write-combined DMA block with 4 KiB-aligned TRE/event rings, programs AP GSI ch 0..3 & ev 0..3 and modem GSI ch 0..3, runs `AP_COMMAND_TX` immediate commands (`mem_setup`, `table_setup`), installs default route to `AP_LAN_RX`, and binds `AP_MODEM_TX` (ch 0, ep 1) & `AP_MODEM_RX` (ch 3, ep 9) with 64 TX/RX buffers.
  - **Critical `DPM OPEN_PORT` pipe order**: TLV `0x11` `{ EMBEDDED (4), iface 1, rx_ep = 1 (AP_MODEM_TX / IPA consumer), tx_ep = 9 (AP_MODEM_RX / IPA producer) }`. Reversing `{9, 1}` succeeds at DPM/WDS but causes the modem to skip `sram v4_filt(0x298)` (`0x9801`) so packets never route.
  - **QMAP framing**: `WDA SET_DATA_FORMAT` link layer `2` (raw-IP), UL/DL aggregation `5` (QMAP, 4-byte BE header `[0x00, mux_id=1, len_hi, len_lo]`, silently ignoring 4-byte `00 00 00 00` QMAP EOF frames).
- **Windows NetAdapterCx bridge (`drivers/spes_wwan_if.h`, `drivers/SpesWwan/driver.c`)**:
  - `SpesWifi v0.32` exposes WDF control device `\Device\SpesWwan` (`IOCTL_SPES_WWAN_ATTACH` / `DETACH`) with spinlock-protected TX/RX callbacks and carrier config getter.
  - `SpesWwan v0.4` (`Root\SpesWwan`, renamed `"Mobile Data"`, 50 Mbps) is a standalone NetAdapterCx 2.2 Ethernet (802.3) adapter with an in-kernel ARP responder (ignoring Windows' own DAD probes) and RFC 2131 DHCP server that automatically assigns the carrier IPv4 address, subnet mask, gateway, DNS servers, and MTU.
  - Critical NetAdapterCx 2.2 pitfalls fixed:
    - Never call `NetAdapterStop` manually inside `EvtDeviceReleaseHardware` (triggers `STATUS_ASSERTION_FAILURE` `0xc0000420` in `netadaptercx.sys`).
    - Never set `pk->Layout.Layer3HeaderLength != 0` with `Layer3Type = NetPacketLayer3TypeIPv4UnspecifiedOptions` (`NetAdapterCx+0x328e0` asserts `Layer3HeaderLength == 0` via `brk #0xf001`); leave Layer 3 layout unset (`Layer2Type = Ethernet`, `Layer2HeaderLength = 14`), matching `SpesWifi`.
    - `WdfTimerCreate` rejects `WdfExecutionLevelPassive` on a default-execution-level parent device (`0xc00000bb`); dispatch timer -> `WDFWORKITEM` runs cleanly at `PASSIVE_LEVEL`.
  - **Wi-Fi + 4G LTE coexistence**: `fMinimizeConnections = 0`, `Wi-Fi` metric `15`, `Mobile Data` metric `500` so both stay connected simultaneously, Wi-Fi is preferred when connected, and 4G LTE takes over automatically when Wi-Fi is off.
  - **Verified live on Ufone 4G LTE (`MCC 410 MNC 03`, APN `ufone.pinternet`, IPv4)**: automatic DHCP (`10.127.187.132`, gw `10.127.187.133`, DNS `39.39.39.39`), `ping 8.8.8.8` 3/3 0% loss (`112–160 ms`), `curl https://example.com` `HTTP/1.1 200 OK`, and live webpage loading in Microsoft Edge with Wi-Fi off.

## 20. Qualcomm Venus Hardware Video Decode (`SpesVenus` v0.6 + `SpesVenusMft`) & `SpesBt` v0.7 Fix

- **Hardware (`spes.dts`, `gcc-khaje.c`, live verified)**:
  - Qualcomm Venus **AR50_LITE / VPU 6.0** (`0x05A00000`, `HW_VERSION = 0x4044014f` = `4.68.335`), HFI v4 (`HFI_VERSION_4XX`).
  - Clocks & GDSCs: `GPLL11` (`0x0140B000`, Lucid Alpha PLL, 600 MHz), `gcc_video_venus_clk_src` (`0x01458060`, 240 MHz), `gcc_venus_gdsc` (`0x0145807C`) and `gcc_vcodec0_gdsc` (`0x01458098`), plus all Venus/VCODEC0 GCC AHB/AXI/SYS branch clocks.
  - SMMU: `apps_smmu` (`0x0C600000`) pass-through CB10/CB11 mapped for `venus_ns` SIDs `0x860` (`SMR11`) and `0x880` (`SMR12`), `GFSR = 0`.
  - Firmware: TrustZone PAS ID `9` loaded to `0x51400000` (`5 MiB`, 10 ELF segments from `C:\Windows\System32\drivers\spes\fw\image\venus.{mdt,b*}`), authenticated via `PAS_INIT_IMAGE`/`MEM_SETUP`/`AUTH_RESET`, followed by `SCM_MP_VIDEO_VAR(0, 0x70800000, 0x01000000, 0x24800000)` (4-arg QCOM SMCCC direct in `x5`) and `CPU_CS_VCICMD = 1` before `SCM_BOOT_SET_REM_STATE(1, 0)`.
  - Firmware version: `14:VIDEO.VE.6.0-00049-PROD-1`. Decoder codecs `0x00007002` (**H.264, HEVC, VP8, VP9**), encoder codecs `0x0002b002`. AR50_LITE max resolution: `1920x1920` / `8160 MBs` (1080p).
  - DMA window constraint: all Venus HFI/session DMA buffers must reside below `0xD8000000` (`VENUS_DMA_LO = 0x70800000`, `VENUS_DMA_HI = 0xD7FFFFFF`).
- **Kernel driver (`drivers/SpesVenus/`, `Root\SpesVenus`, v0.6)**:
  - Exposes `\Device\SpesVenus` (`\\.\SpesVenus`) with AppContainer-accessible SDDL (`SY`, `BA`, `WD`, `AC`) and IOCTLs in `drivers/spes_venus_if.h` (`GET_INFO`, `OPEN`, `CLOSE`, `DECODE_IN`, `DECODE_OUT`, `FLUSH`).
  - Uses HFI v4 split DPB (`HFI_BUFFER_OUTPUT`, `NV12_UBWC`) + OPB (`HFI_BUFFER_OUTPUT2`, hardware-detiled linear `NV12`), dynamic `SEQ_CHANGED` reconfiguration, `KMUTEX` (`PASSIVE_LEVEL` safe for `VLog` + DMA), and single-owner session guard (`OwnerFile`).
  - Verified live via `tvenus.exe`: `320x240` (10/10 frames, **58.9 fps**, valid pixel checksums, EOS) and `640x480` (15/15 frames, **49.3 fps**, 0 HFI errors/warnings).
- **Windows Media Foundation MFT (`tools/venus/SpesVenusMft.cpp` -> `C:\Windows\System32\SpesVenusMft.dll`)**:
  - Registers COM CLSID `{53504553-5645-4E55-534D-465444454301}` (`MFT_ENUM_FLAG_SYNCMFT`) for `H264`, `H264_ES`, `HEVC`, `VP90` -> `MFVideoFormat_NV12`, with `GetAttributes` (`MFT_SUPPORT_DYNAMIC_FORMAT_CHANGE = TRUE`) for UWP Media Player compatibility.
  - Automatically falls back to `CLSID_CMSH264DecoderMFT` for >1080p H.264 streams (exceeding AR50_LITE's 8160 MB limit), non-NV12 output types, or secondary concurrent streams while Venus is busy.
  - `C:\Program Files\Spes\Tools\ToggleVenusMft.ps1` (`enable`/`disable`/`status`) toggles system-wide Media Foundation H.264 routing (HEVC & VP9 are always primary).
  - Verified live via `mftest.exe` (`IMFSourceReader`, no overrides): `320x240` MP4 (10/10 frames, **43.7 fps**) and `640x480` MP4 (15/15 frames, **38.2 fps**) decoded end-to-end through `SpesVenusMft.dll` -> `SpesVenus.sys` -> Qualcomm Venus hardware.
- **`SpesBt` v0.7 `0x2B` (`PANIC_STACK_SWITCH`) fix**:
  - `MEMORY.DMP` stack analysis traced `0x2B` kernel stack overflows to synchronous `IOCTL_BTHX_READ_HCI` completion inside `BthxEvtIoDeviceControl` recursing with `BTHMINI.sys` when multiple HCI events were queued.
  - Fixed in `drivers/SpesBt/bthx.c` by always queuing `IOCTL_BTHX_READ_HCI` asynchronously and draining packets on `BthxRxThreadProc` via `RxKickEvent` in a flat `O(1)`-stack loop.

## 21. SIM slot and APN [measured 2026-12-22, SpesWifi v0.35]

- `Services\SpesWifi\Parameters`: `SimSlot` 0 = automatic (slot 1, the other one after 60 s without a usable SIM), 1 or 2; `Apn` empty =
  automatic. Read once per start. Spes Control writes both.
- The modem activates slot 1 by itself. For slot 2 the driver sends UIM CHANGE_PROVISIONING_SESSION twice: off, then on for the slot.
- The APN comes from the home network of the SIM (NAS GET_HOME_NETWORK) and `drivers/SpesModem/apn_table.h`: 1408 rows, 837 networks,
  made by `tools/apn/mkapn.py` from GNOME's mobile-broadband-provider-info (public domain). The next row is tried when one is refused.
- Tried: Ufone in slot 1 and Zong in slot 2, both registered with the APN from the list; ping over slot 2 works.
- `SimEnable` = 1 with `DataEnable` = 0 crashes the modem.

## 22. microSD card [measured 2026-12-22, SpesSd v0.4, SpesRpm v0.12]

- SDHC2 `0x04784000`, sdhci-msm v5. `drivers/SpesSd` is a StorPort virtual miniport (`Root\SpesSd`), polled, ADMA2 through one buffer below
  4 GB. 4 bit, High Speed, 50 MHz, 3 V signals. UHS (1.8 V, tuning) is not written.
- `SpesRpm` switches L22 (card) and L5 (pads) off and on again, votes L7, and sets `State\SdRails`; without that `SpesSd` does not start.
- A full controller reset does not finish until its "bus off" power request is answered (`PWRCTL_CTL`). At 400 kHz status bits clear
  slowly: wait until they are gone before the next command.
- At every start 192 KB are read with and without DMA and compared; DMA is only used when they match.
- Speed: 19 MB/s read, 14.5 MB/s write (16 GB card); 3.8 MB/s with 4 KB reads. Written files were compared after a restart of the card, both ways.
- Windows keeps "internal" disks offline to protect the Android partitions. The driver reports the card as removable, so it is not caught.
- Not tried: taking the card out and putting it in while Windows runs, cards of 2 GB or less, UHS cards.
- `Parameters`: `ReadOnly`, `Dma`, `Starting` (guard: 1 after a start that did not finish, then the hardware is left alone).
