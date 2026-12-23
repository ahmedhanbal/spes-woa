# spes-woa

Windows 11 on ARM (Windows-on-ARM, WoA) for the **Redmi Note 11 (spes, SM6225)**.

<p align="center">
  <img src="docs/spes/screenshots/boot-menu.jpeg" width="23%" alt="Silicium Boot Menu on RN11">
  <img src="docs/spes/screenshots/start-menu.jpg" width="23%" alt="Start menu, drawn by the Adreno 610">
  <img src="docs/spes/screenshots/about.jpg" width="23%" alt="Settings, About: Redmi Note 11, Snapdragon 680, Windows 11 Pro 22H2, 10 touch points">
  <img src="docs/spes/screenshots/mobile-data.jpg" width="23%" alt="Mobile Data, SIM1 4G LTE">
</p>
<p align="center">
  <img src="docs/spes/screenshots/device-manager.jpg" width="23%" alt="Device Manager with audio, battery, Bluetooth, Adreno 610 GPU, WCN3950 Wi-Fi, UFS and Snapdragon 680">
  <img src="docs/spes/screenshots/bluetooth.jpg" width="23%" alt="Bluetooth Settings and Quick Settings showing WCN3950 Bluetooth connected to PC">
  <img src="docs/spes/screenshots/wifi.jpg" width="23%" alt="Task Manager: Qualcomm WCN3950 Wi-Fi connected with 802.11n">
  <img src="docs/spes/screenshots/task-manager.jpg" width="23%" alt="Task Manager: Snapdragon 680 with 8 cores and Wi-Fi traffic">
</p>
<p align="center"><i>Windows 11 Pro 22H2 ARM64 on Redmi Note 11 </i></p>

## Status

Windows 11 Pro ARM64 (22H2, build 22621) dual booted by shrinking android userdata parition.

Windows image used: `22621.1_MULTI_ARM64_EN-US.iso` from [archive.org](https://archive.org/details/22621.1-multi-arm-64-en-us_202408).

Legend: ✅ works · 🚧 in progress · ❌ not working

| Area | Feature | Status | Description |
| --- | --- | --- | --- |
| **Boot & system** | Multi Opt Boot Menu | ✅ Works | Dual booted with Android. Options to reboot to Fastboot, Recovery and Android from Silicium Menu |
| **Display & input** | Panel, rotation | ✅ Works | 1080x2400; hardware rotation at 90/180/270 |
| | Touch | ✅ Works | 10-point multitouch |
| | Gestures | ✅ Works | Back-swipe from the left edge, two-finger tap for right click |
| | Brightness | ✅ Works | Auto-brightness via ADSP ambient-light sensor; readable down to 0% |
| **GPU (Adreno 610)** | Desktop (WDDM/DWM) | ✅ Works | Hardware-accelerated desktop at 1025 MHz, up to 60 fps direct scanout |
| | Direct3D 10 | ✅ Works | `d3d10umd`, DWM-only by default |
| | OpenGL | ✅ Works | Mesa Freedreno WGL ICD, OpenGL 4.6 |
| | Direct3D 11 | ✅ Works | 11.1 driver interface for all apps |
| | Vulkan | ✅ Works | Mesa Turnip ICD |
| | Video decode (Direct3D 11) | 🚧 In progress | Works through Venus, still slow: about 21 fps at 720p |
| **Audio** | Speakers | ✅ Works | Stereo output via the Elite ADSP audio path |
| | Headphone jack | ✅ Works | 3.5 mm output, inline mic, plug detection |
| | Microphones | ✅ Works | Dual-mic (`AMIC1` + `AMIC3`) adaptive noise reduction |
| **Connectivity** | Wi-Fi | ✅ Works | WPA2, 802.11g/n |
| | Bluetooth | ✅ Works | WCN3950, Classic + BLE, pairing and file transfer via the inbox Bluetooth stack |
| | USB host | ✅ Works | Drive must be attached while the boot menu is on screen |
| | microSD | ✅ Works | SDHC2, about 19 MB/s read, 14 MB/s write |
| **SIMs** | Mobile data | ✅ Works | 4G LTE over IPA/GSI, SIM 1 or 2, APN list and custom APN |
| | Calls | 🚧 In progress | Design only; Not yet implemented |
| **Sensors** | Accelerometer, gyro, magnetometer | ✅ Works | Exposed via the ADSP sensors hub |
| | Auto-rotate | ✅ Works | Driven by the accelerometer, with a toggle |
| **Control app** | Spes Control | ✅ Works | Display, mobile data, graphics and restart options |
| **Power** | Battery level | ✅ Works | - |
| | Screen lock | ✅ Works | Power button locks Windows and turns the OLED off; wakes cleanly |
| | Sleep / standby | ❌ Not working | Full Modern Standby (S0ix) not implemented; screen-off only (see Power below) |
| **Video decode** | Hardware decode (Venus VPU) | ✅ Works | H.264 / HEVC / VP9 via a Media Foundation MFT, verified with test clips |
| **Not supported yet** | Camera | ❌ Not working | - |
| | Fingerprint sensor | ❌ Not working | - |

Do not install Windows 11 24H2 or later: it does not start on this SoC. The steps in `tools/winusb/install` are for this
phone only, and changing partitions or boot slots can cost you your data. Details and measured facts: `docs/spes/HANDOFF.md`.
What comes next: `docs/spes/ROADMAP.md`.

## Try it out

**At your own risk, and only on the Redmi Note 11 (spes).** You need an unlocked bootloader, OrangeFox recovery, a Windows PC with
WSL (Ubuntu), Git Bash, Python, adb and fastboot. Copy everything you want to keep to another device first.

There are two ways:

| | USB drive | Internal storage |
| --- | --- | --- |
| Needs | OTG adapter and a USB drive of 32 GB or more | 30 GB or more free in Android |
| Changes on the phone | only the boot image, or nothing at all | Android's `userdata` is made smaller, two new partitions |
| Risk | low | **you can lose all data on the phone** |

Start with the USB drive.

### 1. Prepare on the PC (both ways)

1. Download the files of the [latest release](https://github.com/ahmedhanbal/spes-woa/releases/latest), unpack the zips and clone this repo.
2. Download [22621.1_MULTI_ARM64_EN-US.iso](https://archive.org/details/22621.1-multi-arm-64-en-us_202408) and mount it. `E:` is used below.
3. In WSL, in the folder of this repo, take the registry files out of the image and prepare them. Use `usb` for the USB drive and
   `internal` for internal storage. If the ISO has `install.wim`, use that name.

   ```bash
   sudo apt install wimtools python3-hivex
   sudo mkdir -p /mnt/e && sudo mount -t drvfs E: /mnt/e
   wimlib-imagex extract /mnt/e/sources/install.esd 2 /Windows/System32/config/SYSTEM /Windows/System32/config/SOFTWARE --dest-dir=hives
   python3 tools/winpe/hive.py usb hives/SYSTEM hives/SOFTWARE
   ```
4. The Windows user is called `user` and has no password. Name and time zone are in `tools/winusb/unattend.xml`. The user must not be
   called `SPES`.

### 2a. USB drive

In PowerShell as administrator. **This erases the drive.** Take serial and size from the first command, the size in whole GB, rounded down.

```powershell
Get-Disk | Format-Table Number, FriendlyName, BusType, SerialNumber, @{n='GB';e={[math]::Floor($_.Size/1GB)}}
powershell -ExecutionPolicy Bypass -File tools\winusb\build-usb.ps1 -Serial <serial> -SizeGB <GB> -Image C:\spes\usb.vhdx -Iso E:\ -Drivers <unpacked zip>\drivers -Hives hives
```

It must end with `RESULT: OK`. Go on with step 3 and connect the drive before the boot menu appears.

### 2b. Internal storage, by shrinking userdata

Do not start Android between the steps of the script: Android grows `userdata` back at every start.

1. Back up your data to another device. Start OrangeFox and **enter your pattern or passcode, so that your data is decrypted**. You must see
   your files in its file manager. The script stops if data is still encrypted.
2. In Git Bash, in the unpacked `internal-install` zip (adb inside WSL does not see the phone). If `python3` is not found, put
   `PYTHON=python` in front. 30 is the size for Windows in GB. The script saves the partition table, checks
   the file system and asks before every change:

   ```bash
   ./shrink-userdata.sh backup 30
   ```
3. Start Android and check that your apps and files are there. Keep a copy of the `backup` folder on the PC.
4. Build Windows for the new partitions, in PowerShell as administrator, with the registry files made with `internal`:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\winufs\build-ufs.ps1 -Gpt <backup folder>\image -Out C:\spes\ufs -Iso E:\ -Drivers <unpacked zip>\drivers -Hives hives
   ```
5. Start OrangeFox again and write it. This only touches the new partitions `esp` and `win`:

   ```bash
   ./write-ufs.sh /c/spes/ufs backup/image ./apply_image
   ```

Never write the old partition table back after this.

If the script stops with **DO NOT START ANDROID**, leave the phone in recovery, keep the `backup` folder and open an issue.

### 3. Boot menu

Test it first, this writes nothing to the phone:

```
fastboot boot boot.img
```

To keep it, look at the active slot:

```
fastboot getvar current-slot
```

Only if it is `a`:

```
fastboot flash boot_b boot.img
fastboot set_active b
fastboot reboot
```

If it is `b`, do not flash: Android starts from that slot. Use `fastboot boot` instead.

The menu starts Windows after 5 seconds. Back to Android: the Android tile in the menu, or `fastboot set_active a`.

### 4. Firmware and drivers

Windows starts with touch and Spes Control. The other drivers need firmware from **your own phone**. On rooted Android run `adb shell`,
`su`, then:

```sh
mkdir -p /sdcard/fw/efs /sdcard/fw/gpu
for p in modemst1 modemst2 fsg fsc; do dd if=/dev/block/by-name/$p of=/sdcard/fw/efs/$p.bin; done
cp -r /vendor/firmware_mnt/image /sdcard/fw/image
cp -r /vendor/bt_firmware/image /sdcard/fw/bt
cp /vendor/firmware/a610_zap.* /vendor/firmware/a630_sqe.fw /sdcard/fw/gpu/
```

Copy the folder `fw` to `C:\Windows\System32\drivers\spes\` in Windows and delete it from the phone. `fw/efs` holds your IMEI and
calibration: never share it and never use the files of another phone.

Then install the drivers as described in `INSTALL.txt` in the drivers zip.

## Credits
 - Initially Based on [topaz-woa](https://github.com/MakrSas/topaz-woa) for the Redmi Note 12 4G, which has the same Bengal SoC family.
 - Uses [Project Silicium](https://github.com/Project-Silicium) for UEFI menu 

## License

[BSD-2-Clause-Patent](LICENSE). Some parts keep other licenses (MS-PL, GPL-2.0, ISC, MIT): see [NOTICE.md](NOTICE.md).

## Directory structure

```
spes-woa/
├── README.md                     
├── NOTICE.md                     third-party notices and where this tree came from
├── .github/workflows/            CI inherited from topaz-woa (build.yml, mesa.yml), not adapted
├── docs/
│   ├── spes/
│   │   ├── HANDOFF.md            full state of the port, register decode, open questions, next steps
│   │   └── hw-snapshots/         SUMMARY.txt, dt_memory_reserved.txt, iomem_ram_reserved.txt from the phone
│   └── reference-topaz/          original topaz docs, README and device logs, unchanged
│       ├── README-topaz-woa.md
│       ├── ROADMAP.md, NOTES_*.md, P*_*.md, HANDOFF_*.md, STATUS_wifi.md ...
│       └── logs/                 Battery/Modem logs from topaz
├── uefi/
│   ├── build_spes_uefi.sh        builds the UEFI from a Mu-Silicium checkout 
│   ├── mu_v4pack.sh              repacks the image as boot header v4 (edit hardcoded paths)
│   ├── SpesOtgDxe/               DXE driver: USB host/OTG boost, boot menu, A/B slot, modem/WLAN firmware bring-up
│   ├── SpesBootGraphicsLib/      boot picture / full-screen text mode
│   ├── acpi/                     spes-DSDT-xhci.dsl/.aml (xhci + GPU0; topaz-derived)
│   ├── winre/                    mkwinre.py + third_party/ (WinRE-look menu assets, see NOTICE.md)
│   └── patches/
│       ├── mu-memorymap-spes.patch   spes reserved regions + DXE heap move to 0x63900000
│       ├── mu-spesotg.diff           adds SpesOtgDxe to spesPkg dsc + DXE.inc
│       ├── mu-fat-fixes.patch        Mu_Basecore FAT fixes
│       ├── spes-dsdt-xhci.diff       DSDT change description (informational)
│       └── reference-tapas/          original tapas memory-map patch and obsolete no-USB diff, unchanged
├── drivers/                      Windows drivers (WDF/KMDF + display), topaz logic under spes names
│   ├── SpesTouch/  SpesDisplay/  SpesBacklight/  SpesButtons/
│   ├── SpesBattery/              max77729.c for spes; the topaz files next to it are not built
│   ├── SpesCpu/  SpesRpm/  SpesGpu/  SpesGpuW/  SpesWifi/  SpesModem/
│   └── SpesAudio/  SpesSpeaker/  SpesBt/  SpesSd/
├── mesa-overlay/                 Mesa freedreno WDDM overlay and patches (spesgpu_*)
├── tools/
│   ├── android/spes_dump.sh      root script: DT, iomem, partitions, buses, power/touch/display info
│   ├── spes-boot.sh              fastboot boot helper
│   ├── deploy/                   Windows-side install and log scripts
│   ├── gpu/  gputest/            GPU benchmarks and tests
│   ├── ci/                       CI helpers
│   └── bcdsys_update_device_spes.sh, unattend.xml, cpu-bench.ps1, canary.S
└── reference/
    └── max77729-linux/           Linux max77729 charger/fuel-gauge driver sources (GPL, from ahmedhanbal's spes kernel)
```
