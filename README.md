# spes-woa

Windows 11 on ARM for the **Redmi Note 11 (spes, SM6225)**.

<p align="center">
  <img src="docs/spes/screenshots/desktop.jpg" width="23%" alt="Windows 11 desktop on the Redmi Note 11">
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

Windows 11 Pro ARM64 (22H2, build 22621) runs from the internal storage, next to Android. Tested on one phone (4 GB RAM).

| Feature                                                   | State                                                     |
| --------------------------------------------------------- | --------------------------------------------------------- |
| UEFI boot menu: Windows, Android, OrangeFox, Fastboot     | works, from `boot_b` or with `fastboot boot`              |
| Display, touch (10 points), screen rotation (90/180/270)  | works                                                     |
| Adreno 610, desktop drawn by the GPU                      | works at 1025 MHz (up to 60 fps direct scanout)           |
| CPU at its stock top speeds                               | works                                                     |
| Wi-Fi (WPA2, 802.11g and n)                               | works                                                     |
| Bluetooth (WCN3950, Classic + BLE, pairing, file transfer)| works (`SpesBt`, inbox Windows Bluetooth stack)           |
| Sensors (ADSP hub: accel, gyro, mag, ambient light)       | works: auto-brightness and auto-rotation with toggles     |
| Battery level                                             | works, read only                                          |
| Volume buttons, power button locks + OLED screen off      | work (wakes cleanly on power button)                      |
| Gestures: back from the left edge, two-finger right click | work                                                      |
| USB host                                                  | works when the drive is attached in the boot menu         |
| Speakers & 3.5 mm headphone jack                          | work: stereo speakers, headphones, inline mic, plug detect|
| Microphones                                               | work: dual-mic (`AMIC1`+`AMIC3`) noise reduction + headset|
| Mobile data, calls, camera, fingerprint, S0ix standby     | not working                                               |

Do not install Windows 11 24H2 or later: it does not start on this SoC. The steps in `tools/winusb/install` are for this
phone only, and changing partitions or boot slots can cost you your data. Details and measured facts: `docs/spes/HANDOFF.md`.
What comes next: `docs/spes/ROADMAP.md`.

Based on [topaz-woa](https://github.com/MakrSas/topaz-woa) for the Redmi Note 12 4G, which has the same SoC family.

## Naming

Files and identifiers were renamed from Topaz/tapas to Spes/spes. Code that is specific to spes: the max77729 charger, gauge and
Type-C parts, the memory addresses, the audio path for the older Elite firmware and the aw87559 amps. The originals are in
`docs/reference-topaz/` and `uefi/patches/reference-tapas/`.

## Directory structure

```
spes-woa/
├── README.md                     this file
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
│   └── SpesAudio/  SpesSpeaker/  SpesBt/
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

## Build order

1. Build the UEFI: `uefi/build_spes_uefi.sh <Mu-Silicium checkout> out.img` (needs adapting and testing for spes).
2. `fastboot boot out.img`, never flash untested images.
3. Follow `docs/spes/HANDOFF.md` section 8.
