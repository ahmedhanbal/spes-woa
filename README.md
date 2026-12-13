# spes-woa

Windows 11 on ARM for the **Redmi Note 11 (spes, SM6225)**.

> **LLM / new contributor: start with [`docs/spes/LLM_HANDOVER.md`](docs/spes/LLM_HANDOVER.md).** It has the rules, setup for Ubuntu/WSL2, current state and next steps.

<p align="center">
  <img src="docs/spes/screenshots/about.png" width="30%" alt="Settings > About: Redmi Note 11, Snapdragon 680, Windows 11 Pro 22H2, 10 touch points">
  <img src="docs/spes/screenshots/settings.png" width="30%" alt="Windows 11 Settings on the Redmi Note 11">
  <img src="docs/spes/screenshots/task-manager.png" width="30%" alt="Task Manager showing the Snapdragon 680 with 8 cores">
</p>
<p align="center"><i>Windows 11 Pro ARM64 on the Redmi Note 11, running from a USB stick (2026-12-13)</i></p>

## Status

The UEFI menu boots on spes (display and buttons work). Touch works in the menu. Windows PE (ARM64 22621) boots from the SD card, with working touch input and an on-screen keyboard. Full Windows 11 runs from a USB stick up to the desktop with working touch. Audio, Wi-Fi and GPU acceleration do not work yet. This repo is the starting point: a renamed copy of the working
[topaz-woa](https://github.com/MakrSas/topaz-woa) port (Redmi Note 12 4G, same SoC family), plus the
spes data collected so far.

What exists for spes today:

- a hardware/memory-map dump of the phone (`docs/spes/hw-snapshots/`, script in `tools/android/`)
- a spes UEFI memory-map patch for Mu-Silicium (`uefi/patches/mu-memorymap-spes.patch`), dry-run applied only
- a max77729 OTG-boost variant of the UEFI USB/boot DXE (`uefi/SpesOtgDxe`, `SPES_CHG_MAX77729`), not built or run
- measured max77729 charger register snapshots and the topaz-vs-spes hardware comparison (`docs/spes/HANDOFF.md`)

Not done: building the UEFI for spes, any boot on hardware, touch AVDD change, Type-C/PD and battery
for max77729, DSDT for spes. Start with `docs/spes/HANDOFF.md`.

## Naming caveat

Every file, directory and identifier was renamed Topaz/tapas -> Spes/spes, but the logic is still
the topaz code. Comments and hardware logic (bq25890 charger, rt1711h Type-C, sm5602 gauge, ln8000,
FT5452 AVDD on GPIO36, ...) describe topaz until ported. The only spes-specific code so far is the
`#ifdef SPES_CHG_MAX77729` path in `uefi/SpesOtgDxe/SpesOtgDxe.c`. The Windows hardware IDs
(`TPZ...`) and the AML in `uefi/acpi/spes-DSDT-xhci.aml` are unchanged from topaz.
Originals are untouched in `docs/reference-topaz/` and `uefi/patches/reference-tapas/`.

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
│   ├── build_spes_uefi.sh        builds the UEFI from a Mu-Silicium checkout (inherited, not yet run for spes)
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
│   ├── SpesBattery/              bq25890/rt1711h/sm5602/ln8000 code: needs a max77729 rewrite
│   ├── SpesCpu/  SpesRpm/  SpesGpu/  SpesGpuW/  SpesWifi/  SpesModem/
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
