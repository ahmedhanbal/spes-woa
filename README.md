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

## Credits
 - Initially Based on [topaz-woa](https://github.com/MakrSas/topaz-woa) for the Redmi Note 12 4G, which has the same Bengal SoC family.
 - Uses [Project Silicium](https://github.com/Project-Silicium) for UEFI menu 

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
